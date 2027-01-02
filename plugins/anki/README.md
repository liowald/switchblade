# Anki

Run Anki with [AnkiConnect](https://ankiweb.net/shared/info/2055492159) v6 on
the same machine. The plugin talks only to `http://127.0.0.1:8765/`. It has
no clipboard, selection, credential or storage permissions. It cannot use an
API key. Keep any existing access controls in place.

| Command | What happens |
| --- | --- |
| Anki Decks (`decks`) | Filter the deck list locally. Press Return on a deck to open its overview in Anki. |
| Browse Anki Cards (`browsecards`) | Submit an [Anki search](https://docs.ankiweb.net/searching.html) such as `is:due` to open the browser. |
| Add Anki Card (`addcard`) | Press Return to open Anki’s Add Cards window. Choose the note type, edit and save in Anki. |
| Anki Review Stats (`viewstats`) | View today’s answer count. Press Return for up to seven recent study days. |

Use Command-R or Ctrl-R in Decks or Stats to refresh. The plugin never saves
a card, changes a review schedule or renders card HTML. Anki handles searches
and keeps its own browser history.

Searches and deck names are limited to 512 UTF-8 bytes. Switchblade displays
up to 512 decks and cancels replies over 16 KiB. A broad search can already
be open in Anki when the limit is reached. View long histories in Anki’s
Statistics window.

Build from the Switchblade root using the [plugin toolchain](../../docs/PLUGINS.md).

```sh
scripts/build-plugin.sh plugins/anki
switchblade ext validate plugins/anki
switchblade ext install plugins/anki
```

The tests in `anki_tests.blood` use synthetic responses and mock HTTP and
shell services. They run without Anki.
