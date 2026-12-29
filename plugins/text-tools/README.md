# Text Tools

Run **Ask Local AI**, **Translate to English**, **Translate to German**, or a writing command from Switchblade. The writing commands correct spelling and grammar, shorten or polish text, adjust tone, summarize, extract actions, structure notes and draft prompts for Astra, Opus or Fable. All 13 use local Qwen. The prompt commands only edit drafts.

1. Start an OpenAI-compatible endpoint at `http://127.0.0.1:1234/v1/chat/completions` serving `qwen/qwen3.5-9b`. Check that you trust the service listening there and its retention settings.
2. From the repository root, build and install with the [pinned Blood toolchain and wasm-ld](../../docs/PLUGINS.md).

   ```sh
   scripts/build-plugin.sh plugins/text-tools
   switchblade ext validate plugins/text-tools
   switchblade ext install plugins/text-tools
   ```

3. Open **AI Text Tools** to filter the full list, or choose an individual command. Edit the selection if available, or type or paste into the field. Shift-Return inserts a line break. Return submits short input. For multiline text, tabs or more than 48 UTF-8 bytes, Return first shows a review. Choose **Send to Qwen** to continue.
4. Review the answer. If a writing edit changes a number, link, code span, double-brace placeholder or common English or German qualifier, a comparison opens first. Check the original and the result, then choose **View Result** or **Edit Input**. This check compares details in order. It can flag a harmless reordering or miss a change in meaning.
5. Return on the result copies it. Use **Compare with Original** to revisit an edit. **Use Result in Another Tool** opens the picker with a fresh draft when the answer fits. It carries over only the answer and waits for your next submission.

Escape returns to the input and cancels a pending request. In **Ask Local AI**, choose **Ask Follow-Up** in Actions to include the previous conversation, or **New Conversation** to start fresh.

The plugin never reads the clipboard, pastes into an editor, logs text, saves conversations or retries with a cloud provider. Switchblade grants access to the selection at launch, clipboard writes on request, notifications and the single loopback origin. Opening, typing or refreshing sends nothing. The host disables redirects.

Each input is limited to 8 KiB and 16 KiB after nested JSON escaping. Ask can include up to three previous exchanges totaling 12 KiB. Closing the plugin discards the conversation. Replies must complete within 90 seconds and 2,048 output tokens. Review names, numbers and claims before using generated text.

## Test offline

Run `scripts/build-plugin.sh plugins/text-tools --test` at the repository root.
The [plugin guide](../../docs/PLUGINS.md#testing-a-plugin) explains the test environment.
