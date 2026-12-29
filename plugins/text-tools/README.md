# Text Tools

Run **Ask Local AI**, **Translate to English**, **Translate to German**, or a writing command from Switchblade. The writing commands correct spelling and grammar, shorten or polish text, adjust tone, summarize, extract actions, structure notes and draft prompts for Astra, Opus or Fable. All 13 use local Qwen. The prompt commands only edit drafts.

1. Start an OpenAI-compatible endpoint at `http://127.0.0.1:1234/v1/chat/completions` serving `qwen/qwen3.5-9b`. Check that you trust the service listening there and its retention settings.
2. From the repository root, build and install with the [pinned Blood toolchain and wasm-ld](../../docs/PLUGINS.md).

   ```sh
   scripts/build-plugin.sh plugins/text-tools
   switchblade ext validate plugins/text-tools
   switchblade ext install plugins/text-tools
   ```

3. Open **AI Text Tools** to filter the list, or choose a command by name. The default workflow opens an editable draft. Shift-Return inserts a line break. Return submits short input. For multiline text, tabs or more than 48 UTF-8 bytes, Return first shows a review. Choose **Send to Qwen** to continue.
4. Review the answer. If a writing edit changes a number, link, code span, double-brace placeholder or common English or German qualifier, a comparison opens first. Check the original and the result, then choose **View Result** or **Edit Input**. This check compares details in order. It can flag a harmless reordering or miss a change in meaning.
5. Return on the result copies it. Use **Compare with Original** to revisit an edit. **Use Result in Another Tool** opens the picker with a fresh draft when the answer fits. It carries over only the answer and waits for your next submission.

Escape returns to the input and cancels a pending request. In **Ask Local AI**, choose **Ask Follow-Up** in Actions to include the previous conversation, or **New Conversation** to start fresh.

The plugin never reads the clipboard, logs text, saves conversations or retries with a cloud provider. Only an explicit copy action lets the plugin write the clipboard. The host disables redirects. Opening the picker, typing and refreshing send nothing.

## Enable direct edits

For direct edits the local server must support a strict JSON schema in
`response_format`. The request contains `source_text`. The reply must contain
exactly one `edited_text` string. The plugin rejects echoed requests, extra
fields, incomplete output and hidden control characters. It passes only the
decoded text through the normal review checks. Manual drafts still use plain
text. If you see **Review needed**, reopen the launcher to inspect the reason.

Select text in an editor and run **Fix Spelling and Grammar**, **Optimize Prompt** or another approved writing command. The launcher hides, runs the command once, and updates the selection if it still matches. To start with a draft instead, open **AI Text Tools** and choose **Review Input First** from Actions. Ask and Translate always open drafts.

Direct edits require the matching fork build and a host-owned file named `selection-edits.tsv` alongside the plugin stores in the Switchblade data directory. Create it with mode 0600. Each line holds the command ID, loopback origin, Wasm SHA-256 and manifest SHA-256 in that order, separated by literal tabs. Only approve commands and builds you trust.

From the installed Text Tools directory, print the rows for two commands with this example. Review the rows and add each once to the approval file. Hash the files exactly as installed, including the manifest's line endings.

```sh
wasm=$(shasum -a 256 plugin.wasm | cut -d ' ' -f 1)
manifest=$(shasum -a 256 switchblade.toml | cut -d ' ' -f 1)
for command in fix-spelling-and-grammar optimize-prompt; do
  printf 'ext:text-tools/%s\thttp://127.0.0.1:1234\t%s\t%s\n' "$command" "$wasm" "$manifest"
done
```

Remove a line to revoke a command. After updating either file, review the new build and replace its old rows. A changed build cannot inherit approval or read a selection through the picker.

On macOS grant Accessibility to the installed app. A writable, focused text field or text area must expose its exact range and support the selected-text setter. On Linux the host uses AT-SPI and only writes a completely selected, plain GTK single-line field. GTK 3 entries can expose this information. GTK 4 entries that omit the required states open a manual draft because the host cannot reliably distinguish masked input. Direct edits leave the clipboard alone by default.

### Electron editors on macOS

Some Electron editors report a writable selection but ignore a write. For an editor where ⇧⌘V means **Paste as Text**, you can opt into one targeted paste instead of the selected-text setter. Set the host app’s `SelectionEditPasteAsTextBundleIDs` preference to an array of exact bundle identifiers. This example allows only T3 Code in a development install. Substitute the bundle ID of your launcher if it differs.

```sh
defaults write com.anomaly.switchblade.dev SelectionEditPasteAsTextBundleIDs -array com.t3tools.t3code
```

The host saves the clipboard in memory before the final selection check. It skips protected, promised or unreadable items and snapshots larger than 32 MiB. The replacement is briefly on the Mac clipboard, marked concealed and transient. Other local apps may still be able to read it. Only the host reads the saved snapshot. The plugin and model receive the selected text.

After the editor confirms the replacement, the host restores all saved items unless you copied something else. If the paste is unconfirmed, reopen Switchblade after checking the editor to recover the previous clipboard. Wait if the editor is stuck. A delayed paste could otherwise insert the old clipboard. A new copy supersedes the saved snapshot. To turn the option off, run `defaults delete com.anomaly.switchblade.dev SelectionEditPasteAsTextBundleIDs` with the same launcher ID.

Reopening the launcher cancels a pending request. Unchanged results require no write. If the editor declines a change, or an edit needs review, reopen Switchblade within one minute to inspect it. If the write could not be verified, check the editor before using the result. The host never retries a write.

Each input is limited to 8 KiB and 16 KiB after nested JSON escaping. Ask can include up to three previous exchanges totaling 12 KiB. Closing the plugin discards the conversation. Replies must complete within 90 seconds and 2,048 output tokens. Review names, numbers and claims before using generated text.

## Test offline

Run `scripts/build-plugin.sh plugins/text-tools --test` at the repository root.
For an end-to-end check in a disposable source archive, build the host and the plugin there. Copy `tests/plugin_edit_flow.blood` to `src/plugins/edit_flow_tests.blood` and run `scripts/test.sh src/plugins/edit_flow_tests.blood`. The test runs the compiled guest with offline editor and HTTP fixtures.
The [plugin guide](../../docs/PLUGINS.md#testing-a-plugin) explains the test environment.
