# Palette

Use Switchblade’s **Pick Color** to sample a screen color. Paste its value into
**Convert Color** or **Generate Color Palette**. Palette runs offline and never
reads your selection or clipboard. Press Return to copy a row. Open Actions with
⌘K or Ctrl+K for more formats and favorites.

- **Convert Color** accepts opaque sRGB colors such as `#FC0`, `FFCC00`,
  `rgb(255, 204, 0)`, `hsl(48 100% 50%)` and `gold`. Each row copies the format shown.
- **Generate Color Palette** shows the complement, two analogous colors and a
  triad alongside the base. Grays produce a neutral ramp. Choose **Copy Whole
  Palette** for comma-separated hex values.
- **Color Names** filters 40 common CSS colors. Use **Next Colors** and
  **Previous Colors** in Actions to browse by page.
- **Favorite Colors** lists up to 48 saved swatches, then recent colors.
  Use **Save Favorite** and **Remove Favorite** in Actions. Palette keeps the
  last eight distinct individual colors you copied with this plugin in local
  storage. **Clear Recent Colors** leaves favorites intact.

## Build and test

Build with `scripts/build-plugin.sh plugins/palette` in the repository root.
Validate with `switchblade ext validate plugins/palette`.

Run the native unit tests from the repository root in an isolated Blood workspace
using the pinned compiler on your path.

```sh
stage=$(mktemp -d)
mkdir -p "$stage/libs"
cp -R libs/plugin "$stage/libs/"
cp -R plugins/palette "$stage/guest"
echo 'Workspace { members: ["libs/plugin", "guest"] }' > "$stage/workspace.blood"
(cd "$stage" && blood test guest/*_tests.blood)
```
