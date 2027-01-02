# Notes

Type **notes** or **Raycast Notes** to find **Search Notes**. Type **note**
or **Create Note** to find **New Note**. Both run inside Switchblade.

**Create Daily Note** reopens today’s note for editing. On the first visit
it starts a dated draft. Nothing is saved until you press Return. Changing
the title keeps the date link. An archived daily note opens with **Restore
Note** available. If the launcher cannot supply the local date, enter it as
`YYYY-MM-DD`.

**New Note** opens a blank editor. The first nonempty line becomes the title.
Use Shift + Return for a new line and Return to save. Esc asks before
discarding an edited draft. Save before closing the launcher or reloading
the plugin.

**Search Notes** matches text anywhere in the note, newest edits first.
The list displays simple Markdown headings and bold titles without their
formatting marks. Editing and copying preserve the original Markdown.
Return opens a note, then Return edits it. Use **Actions** to copy,
archive or restore notes. Choose **Show Archive** to search archived notes.
Use **Older Notes** for the next page and Esc for the previous page.

The plugin requests local storage, notifications and clipboard writes.
Only **Copy Note** and **Copy Draft** write to the clipboard. Copied text
can appear in clipboard history. The plugin has no clipboard read,
selection or network access.

Notes stay on this device in Switchblade’s private `plugin-notes.kv`
store. The store is unencrypted. Keep backups private. Each note can use
up to 16 KiB of UTF-8. The 4 MiB plugin limit includes archived notes and
metadata. If saving fails, retry or use **Copy Draft** before leaving.
Resetting plugin data erases all notes, including the archive.

Build and test with `scripts/build-plugin.sh plugins/notes --test`. Install
with `switchblade ext install plugins/notes`. See the [plugin testing
guide](../../docs/PLUGINS.md#testing-a-plugin) for details.
