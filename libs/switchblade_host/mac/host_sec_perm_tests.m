// Included by host_sec_tests.m. Pure unit tests for Automation (Apple Events) preflight decision
// policy, browser ordering, and single-prompt-per-pass gating without triggering real TCC dialogs.

static void test_ae_permission_policy(void) {
    // Already granted runs silently whether or not prompting is allowed.
    SEC_CHECK(g2_ae_decide(noErr, false) == G2AeRun);
    SEC_CHECK(g2_ae_decide(noErr, true) == G2AeRun);

    // Undetermined only asks when the caller explicitly permits prompting.
    SEC_CHECK(g2_ae_decide(errAEEventWouldRequireUserConsent, false) == G2AeSkip);
    SEC_CHECK(g2_ae_decide(errAEEventWouldRequireUserConsent, true) == G2AeAsk);

    // Denied, stopped, and malformed targets are always skipped.
    SEC_CHECK(g2_ae_decide(errAEEventNotPermitted, false) == G2AeSkip);
    SEC_CHECK(g2_ae_decide(errAEEventNotPermitted, true) == G2AeSkip);
    SEC_CHECK(g2_ae_decide(procNotFound, false) == G2AeSkip);
    SEC_CHECK(g2_ae_decide(procNotFound, true) == G2AeSkip);
    SEC_CHECK(g2_ae_decide(paramErr, false) == G2AeSkip);
    SEC_CHECK(g2_ae_decide(paramErr, true) == G2AeSkip);

    // Empty or non-running targets return procNotFound before consulting TCC.
    SEC_CHECK(g2_ae_permission(nil, false) == procNotFound);
    SEC_CHECK(g2_ae_permission(@"", true) == procNotFound);
    SEC_CHECK(g2_ae_permission(@"com.anomaly.switchblade.nonexistent.test", true) == procNotFound);

    // Browser ordering keeps table order for nil/unknown and promotes a recognized frontmost browser.
    size_t order[G2_BROWSER_COUNT];
    tabs_build_order(nil, order);
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) SEC_CHECK(order[i] == i);

    tabs_build_order(@"com.example.unknown", order);
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) SEC_CHECK(order[i] == i);

    const G2BrowserSpec *table = g2_browsers();
    size_t brave = G2_BROWSER_COUNT, chrome = G2_BROWSER_COUNT, safari = G2_BROWSER_COUNT, arc = G2_BROWSER_COUNT;
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) {
        if (strcmp(table[i].bundle_id, "com.brave.Browser") == 0) brave = i;
        if (strcmp(table[i].bundle_id, "com.google.Chrome") == 0) chrome = i;
        if (strcmp(table[i].bundle_id, "com.apple.Safari") == 0) safari = i;
        if (strcmp(table[i].bundle_id, "company.thebrowser.Browser") == 0) arc = i;
    }
    SEC_CHECK(brave < G2_BROWSER_COUNT && chrome < G2_BROWSER_COUNT &&
              safari < G2_BROWSER_COUNT && arc < G2_BROWSER_COUNT);

    tabs_build_order(@"com.apple.Safari", order);
    SEC_CHECK(order[0] == safari);
    bool seen[G2_BROWSER_COUNT] = { false };
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) {
        SEC_CHECK(order[i] < G2_BROWSER_COUNT && !seen[order[i]]);
        seen[order[i]] = true;
    }

    // Three undetermined running browsers: only the preferred one is asked in a single pass.
    OSStatus perms[G2_BROWSER_COUNT];
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) perms[i] = procNotFound;
    perms[brave] = errAEEventWouldRequireUserConsent;
    perms[chrome] = errAEEventWouldRequireUserConsent;
    perms[safari] = errAEEventWouldRequireUserConsent;

    G2AeDecision plan[G2_BROWSER_COUNT];
    tabs_plan_pass(perms, order, plan);
    SEC_CHECK(plan[safari] == G2AeAsk);
    SEC_CHECK(plan[brave] == G2AeSkip);
    SEC_CHECK(plan[chrome] == G2AeSkip);
    SEC_CHECK(plan[arc] == G2AeSkip);

    // Mixed state: granted runs, denied skips, and only the first undetermined browser asks.
    perms[brave] = noErr;
    perms[chrome] = errAEEventNotPermitted;
    perms[safari] = errAEEventWouldRequireUserConsent;
    perms[arc] = errAEEventWouldRequireUserConsent;
    tabs_plan_pass(perms, order, plan);
    SEC_CHECK(plan[brave] == G2AeRun);
    SEC_CHECK(plan[chrome] == G2AeSkip);
    SEC_CHECK(plan[safari] == G2AeAsk);
    SEC_CHECK(plan[arc] == G2AeSkip);

    // All denied or stopped: nothing runs and nothing asks.
    perms[brave] = errAEEventNotPermitted;
    perms[safari] = errAEEventNotPermitted;
    perms[arc] = procNotFound;
    tabs_plan_pass(perms, order, plan);
    for (size_t i = 0; i < G2_BROWSER_COUNT; i++) SEC_CHECK(plan[i] == G2AeSkip);

    // Blur suppression starts inactive.
    SEC_CHECK(!gui2_tabs_perm_prompt_active());

    // Media AppleScript fallbacks address targets by bundle id to match the preflight check.
    SEC_CHECK([media_music_source(@"com.spotify.client") containsString:@"tell application id \"com.spotify.client\""]);
    SEC_CHECK([media_tab_source(@"com.brave.Browser", false) containsString:@"tell application id \"com.brave.Browser\""]);

    // Password-manager app ID guard covers all Deadbolt IDs and major managers without false positives.
    NSArray<NSString *> *blocked_ids = @[
        @"anomaly.deadbolt",
        @"anomaly.deadbolt.helper",
        @"ly.anoma.deadbolt",
        @"ly.anoma.deadbolt.helper",
        @"com.anomaly.deadbolt",
        @"com.kitlangton.deadbolt",
        @"com.1password",
        @"com.1password.1password",
        @"com.agilebits.onepassword7",
        @"com.bitwarden.desktop",
        @"com.apple.Passwords",
        @"com.apple.passwords",
        @"com.apple.keychainaccess",
        @"org.keepassxc.keepassxc",
        @"me.proton.pass.electron",
        @"in.sinew.Enpass-Desktop.App",
        @"com.dashlane.Dashlane",
        @"com.lastpass.lastpassmacdesktop",
        @"com.keepersecurity.passwordmanager",
        @"com.nordpass.macos.NordPass",
        @"com.nordsec.nordpass",
        @"com.SiberSystems.RoboForm",
        @"pw.buttercup.desktop",
    ];
    for (NSString *app_id in blocked_ids) {
        SEC_CHECK(g2_is_password_manager_app_id(app_id));
    }
    SEC_CHECK(!g2_is_password_manager_app_id(nil));
    for (NSString *app_id in @[
        @"",
        @"com.apple.Safari",
        @"com.anomaly.switchblade",
        @"com.1passwordfake",
        @"com.bitwardenfake",
        @"com.example.compass",
        @"com.example.passport",
    ]) {
        SEC_CHECK(!g2_is_password_manager_app_id(app_id));
    }
}
