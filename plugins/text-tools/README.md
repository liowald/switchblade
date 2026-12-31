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

### Which editors can apply an edit?

**macOS.** Grant Accessibility to the installed app. Switchblade checks the focused field, window, selection range and text again before changing anything. Text areas, text fields, search fields and editable combo boxes can use the native selected-text setter. If a field lacks a focus attribute, its app must confirm both the window and the editor. Switchblade can wait for a delayed response and verify the inserted range using plain or attributed text. It never retries the write.

**Linux.** Compatible plain GTK entries and text areas support whole-field selections. In a short GTK 4 text area such as GNOME Text Editor, you can also select just part of a paragraph. Only the selection goes to the plugin and Qwen. Linux never uses the clipboard to apply an edit.

- [Single-line entries](https://docs.gtk.org/gtk3/method.Entry.set_max_length.html) can silently truncate longer text. Switchblade can replace the whole entry with the same number of characters or fewer. Longer answers and partial single-line selections go to review when readable.
- [AT-SPI](https://gnome.pages.gitlab.gnome.org/at-spi2-core/libatspi/iface.EditableText.html) can replace a whole field in one call. For a partial edit, the native host keeps a temporary copy of the plain buffer in memory. It checks the selection, surrounding bytes, formatting, focus and available Undo and Redo actions again before writing. It verifies the complete result afterward. A change can still race the final check.
- Both the old and new GTK 4 buffers must fit in 256 characters. GNOME Text Editor’s temporary spelling underlines are allowed. If Undo or Redo is available, even selecting the whole GTK 4 document sends the result to review. Longer documents also use review when the selection is readable. Masked, hidden or ambiguous fields cannot authorize a write.
- After verifying the result, Switchblade asks GTK to put the caret just after the replacement. It skips this step if the focus, caret or selection has changed. An editor that declines can leave the caret at the document end.
- [GTK’s whole-buffer operation](https://docs.gtk.org/gtk4/method.TextBuffer.set_text.html) cannot be undone with Ctrl-Z. After a successful GTK 4 edit, reopen Switchblade within a minute and choose **Compare with Original** or **Edit Input** to recover the selected text. The original is available in that private view without another model request.

If the result needs review, reopen Switchblade within a minute. Return copies a finished result. If the selection can't be read, the command can open an empty draft for manual input.

### Optional paste on macOS

Direct edits leave the clipboard alone by default. Some editors advertise a selected-text setter but silently ignore it. You can opt individual applications into a single paste of plain text. Choose the shortcut supported by the editor and specify its exact bundle identifier in **one** preference. Conflicting entries are blocked.

- `SelectionEditPasteBundleIDs` sends ⌘V.
- `SelectionEditPasteAsTextBundleIDs` sends ⇧⌘V for Electron editors where that shortcut means **Paste as Text**.

The examples below use a development install. Substitute the launcher's bundle ID and choose only the apps you trust.

```sh
defaults write com.anomaly.switchblade.dev SelectionEditPasteBundleIDs -array-add com.apple.Safari
defaults write com.anomaly.switchblade.dev SelectionEditPasteAsTextBundleIDs -array-add com.t3tools.t3code
```

The host saves the clipboard in memory before the final selection check. It skips protected, promised or unreadable items and snapshots larger than 32 MiB. The replacement is briefly on the Mac clipboard, marked concealed and transient. Other local apps may still be able to read it. Only the host reads the saved snapshot. The plugin and model receive the selected text.

After the editor confirms the replacement, the host restores all saved items unless you copied something else. If the paste is unconfirmed, reopen Switchblade after checking the editor to recover the previous clipboard. Wait if the editor is stuck. A delayed paste could otherwise insert the old clipboard. A new copy supersedes the saved snapshot. To turn off a shortcut for all apps, remove its preference with `defaults delete`, using the same launcher ID and preference name.

Reopening the launcher cancels a pending request. Unchanged results require no write. If the editor declines a change, or an edit needs review, reopen Switchblade within one minute to inspect it. If the write could not be verified, check the editor before using the result. The host never retries a write.

Each input is limited to 8 KiB and 16 KiB after nested JSON escaping. Ask can include up to three previous exchanges totaling 12 KiB. Closing the plugin discards the conversation. Replies must complete within 90 seconds and 2,048 output tokens. Review names, numbers and claims before using generated text.

## Test offline

Run `scripts/build-plugin.sh plugins/text-tools --test` at the repository root.
For an end-to-end check in a disposable source archive, build the host and the plugin there. Copy `tests/plugin_edit_flow.blood` to `src/plugins/edit_flow_tests.blood` and run `scripts/test.sh src/plugins/edit_flow_tests.blood`. The test runs the compiled guest with offline editor and HTTP fixtures.
The [plugin guide](../../docs/PLUGINS.md#testing-a-plugin) explains the test environment.
