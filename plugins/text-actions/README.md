# Text Actions

Select text, then open **Change Case** or **Clean Links**. If Switchblade has
no selection, type or paste up to 4 KiB into the editor. Shift+Return inserts
a new line. Use Escape to go back and edit.

- **Change Case** (`ext:text-actions/change-case`) shows 21 searchable styles.
  Filter by name and press Return to copy. **View Full Result** in Actions
  shows the full text when the preview ends in an ellipsis. Identifier styles
  split words in names such as `HTTPServer`. Prose styles keep punctuation
  and spacing. Case conversion uses Unicode simple mappings and uppercases
  German ß as SS. Random case stays consistent until the next edit.
- **Clean Links** (`ext:text-actions/clean-links`) previews the entire passage
  before copying. It removes known campaign and click IDs from HTTP(S) URLs
  while preserving fragments, repeated fields, query order and encoding.
  It skips common signature and token formats, ambiguous fields and queries
  with more than 128 fields. Check unfamiliar signed links before copying.

The plugin runs offline. It reads a selection only when invoked and writes
the clipboard only on **Copy Result**. It requests no clipboard read,
network or storage permissions. Both commands are marked sensitive.

Build and validate from the Switchblade repository root.

```sh
scripts/build-plugin.sh plugins/text-actions
switchblade ext validate plugins/text-actions
switchblade ext install plugins/text-actions
```
