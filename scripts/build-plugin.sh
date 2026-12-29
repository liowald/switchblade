#!/usr/bin/env bash
# Build a Switchblade WebAssembly plugin in an isolated staged workspace.
#
#   scripts/build-plugin.sh <plugin-dir> [-o <output.wasm>] [--dev] [--test]
#
# Plugins only need `deps: [Dep { name: "plugin" }]` (no `ffi` and no `@export`).
# Unless the plugin exports `plugin_abi_version` itself, this script generates a
# thin `entry` package that provides `plugin.wasm.Live` (including
# `std.sys.Random`, `std.sys.Clock`, and `std.Log`) around one of:
#   - `pub fn run()` or `pub fn run(ctx: plugin.InitContext)` (instant command)
#   - `pub fn search(query: str) -> plugin.View` (stateless search, optional `on_action`)
#   - `pub struct State` + `pub fn on(mut s: State, ev: plugin.Event)` + `pub fn draw(s: State) -> plugin.View`
#     (with optional `pub fn init(ctx: plugin.InitContext) -> State`)
set -euo pipefail

usage() {
  echo "usage: scripts/build-plugin.sh <plugin-dir> [-o <output.wasm>] [--dev] [--test]" >&2
}

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CALLER_PWD="$(pwd)"

PLUGIN_ARG=""
OUT_ARG=""
PROFILE_FLAG="--release"
RUN_GUEST_TESTS=0

while [ $# -gt 0 ]; do
  case "$1" in
    -o)
      if [ $# -lt 2 ]; then
        echo "build-plugin.sh: -o requires an output path" >&2
        usage
        exit 2
      fi
      OUT_ARG="$2"
      shift 2
      ;;
    --test)
      RUN_GUEST_TESTS=1
      shift
      ;;
    --dev)
      PROFILE_FLAG="--dev"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    -*)
      echo "build-plugin.sh: unknown option: $1" >&2
      usage
      exit 2
      ;;
    *)
      if [ -n "$PLUGIN_ARG" ]; then
        echo "build-plugin.sh: unexpected extra argument: $1" >&2
        usage
        exit 2
      fi
      PLUGIN_ARG="$1"
      shift
      ;;
  esac
done

if [ -z "$PLUGIN_ARG" ]; then
  usage
  exit 2
fi

if [ ! -d "$PLUGIN_ARG" ]; then
  echo "build-plugin.sh: plugin directory not found: $PLUGIN_ARG" >&2
  exit 1
fi
PLUGIN_DIR="$(cd "$PLUGIN_ARG" && pwd)"

if [ ! -f "$PLUGIN_DIR/package.blood" ]; then
  echo "build-plugin.sh: missing $PLUGIN_DIR/package.blood" >&2
  exit 1
fi

if [ -z "$OUT_ARG" ]; then
  OUT="$PLUGIN_DIR/plugin.wasm"
else
  case "$OUT_ARG" in
    /*) OUT="$OUT_ARG" ;;
    *)  OUT="$CALLER_PWD/$OUT_ARG" ;;
  esac
fi

# shellcheck source=scripts/toolchain.sh
. "$ROOT/scripts/toolchain.sh"
if [ ! -x "$BLOOD" ]; then
  echo "build-plugin.sh: missing compiler ($BLOOD). Run ./scripts/bootstrap.sh first." >&2
  exit 1
fi
ensure_std_store || { echo "build-plugin.sh: stdlib setup failed." >&2; exit 1; }

PKG_NAME="$(sed -n 's/^[[:space:]]*name:[[:space:]]*"\([^"]*\)".*/\1/p' "$PLUGIN_DIR/package.blood" | head -n 1)"
if [ -z "$PKG_NAME" ]; then
  echo "build-plugin.sh: could not read package name from $PLUGIN_DIR/package.blood" >&2
  exit 1
fi

STAGE="$(mktemp -d "${TMPDIR:-/tmp}/sb-plugin-build.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

copy_blood_tree() {
  local src_dir="$1"
  local dst_dir="$2"
  local rel file
  mkdir -p "$dst_dir"
  while IFS= read -r file; do
    rel="${file#"$src_dir"/}"
    mkdir -p "$dst_dir/$(dirname "$rel")"
    cp "$file" "$dst_dir/$rel"
  done < <(find "$src_dir" \( -name .blood -o -name .build \) -prune -o -name '*.blood' -type f -print)
}

copy_blood_tree "$ROOT/libs/plugin" "$STAGE/plugin"
sed 's|libs/plugin/|plugin/|g' "$ROOT/libs/plugin/package.blood" > "$STAGE/plugin/package.blood"
copy_blood_tree "$ROOT/plugins/wasm" "$STAGE/plugin-wasm"
copy_blood_tree "$PLUGIN_DIR" "$STAGE/guest"

# Inspect guest sources (excluding package.blood and *_tests.blood) for the entry shape.
GUEST_SRCS=()
while IFS= read -r f; do
  GUEST_SRCS+=("$f")
done < <(find "$STAGE/guest" -name '*.blood' ! -name 'package.blood' ! -name '*_tests.blood' -type f | sort)

if [ "${#GUEST_SRCS[@]}" -eq 0 ]; then
  echo "build-plugin.sh: no .blood source files found in $PLUGIN_DIR" >&2
  exit 1
fi

has_raw_export() {
  grep -qE '@export\([[:space:]]*"plugin_abi_version"[[:space:]]*\)' "${GUEST_SRCS[@]}"
}

# Print the header (up to the opening `{` of the body) for `pub fn <name>(`.
fn_header() {
  local name="$1"
  awk -v fn="$name" '
    BEGIN { in_fn = 0; buf = ""; depth = 0 }
    !in_fn && $0 ~ "^[[:space:]]*pub[[:space:]]+fn[[:space:]]+" fn "\\(" { in_fn = 1 }
    in_fn {
      buf = buf " " $0
      # Stop once we see a `{` after the closing `)` that is not inside `needs { ... }` or `fails { ... }`.
      tmp = buf
      gsub(/needs[[:space:]]*\{[^}]*\}/, "", tmp)
      gsub(/fails[[:space:]]*\{[^}]*\}/, "", tmp)
      if (tmp ~ /\)[^{]*\{/) {
        print buf
        exit 0
      }
    }
  ' "${GUEST_SRCS[@]}"
}

has_fails() {
  printf '%s' "$1" | grep -qE '[[:space:]]fails[[:space:]]*\{'
}

TARGET_PKG="$PKG_NAME"

if has_raw_export; then
  cat > "$STAGE/workspace.blood" <<'EOF'
Workspace {
    members: ["plugin", "plugin-wasm", "guest"]
}
EOF
else
  # Prefer namespace declared in plugin.blood, else the first source file.
  NS_FILE="$STAGE/guest/plugin.blood"
  if [ ! -f "$NS_FILE" ]; then
    NS_FILE="${GUEST_SRCS[0]}"
  fi
  NS="$(sed -n 's/^[[:space:]]*namespace[[:space:]][[:space:]]*\([A-Za-z0-9_.]*\).*/\1/p' "$NS_FILE" | head -n 1)"
  if [ -z "$NS" ]; then
    NS="$(sed -n 's/^[[:space:]]*namespace[[:space:]][[:space:]]*\([A-Za-z0-9_.]*\).*/\1/p' "${GUEST_SRCS[@]}" | head -n 1)"
  fi
  if [ -z "$NS" ]; then
    echo "build-plugin.sh: could not find a namespace declaration in $PLUGIN_DIR" >&2
    exit 1
  fi

  DRAW_HDR="$(fn_header draw)"
  ON_HDR="$(fn_header on)"
  INIT_HDR="$(fn_header init)"
  SEARCH_HDR="$(fn_header search)"
  ON_ACTION_HDR="$(fn_header on_action)"
  RUN_HDR="$(fn_header run)"

  mkdir -p "$STAGE/entry"
  cat > "$STAGE/workspace.blood" <<'EOF'
Workspace {
    members: ["plugin", "plugin-wasm", "guest", "entry"]
}
EOF
  cat > "$STAGE/entry/package.blood" <<EOF
Package {
    name: "sb-plugin-entry"
    caps: []
    deps: [
        Dep { name: "plugin" }
        Dep { name: "plugin.wasm", allow_ffi: true }
        Dep { name: "$PKG_NAME" }
    ]
    ffi: .Some { value: Ffi {
        symbols: ["plugin_*"]
        common: Link {
            ld_flags: ["--allow-undefined", "--export-memory"]
        }
    } }
}
EOF

  if [ -n "$DRAW_HDR" ]; then
    if [ -z "$ON_HDR" ]; then
      echo "build-plugin.sh: $NS defines pub fn draw, so it must also define pub fn on" >&2
      exit 1
    fi
    if [ -n "$INIT_HDR" ]; then
      if has_fails "$INIT_HDR"; then
        INIT_CALL="try {
            let state = $NS.init(ctx)?
            std.hot.box_new<$NS.State>(move state)
        } catch {
            _ => {
                plugin.wasm.write_error(\"plugin init failed\")
                0u64
            }
        }"
      else
        INIT_CALL="let state = $NS.init(ctx)
        std.hot.box_new<$NS.State>(move state)"
      fi
    else
      if has_fails "$ON_HDR"; then
        INIT_CALL="let state = $NS.State {}
        let launch = plugin.Event.Launch { trigger: ctx.trigger, selection: ctx.selection, now_ms: ctx.now_ms }
        try {
            $NS.on(mut state, launch)?
            std.hot.box_new<$NS.State>(move state)
        } catch {
            _ => {
                plugin.wasm.write_error(\"plugin launch failed\")
                0u64
            }
        }"
      else
        INIT_CALL="let state = $NS.State {}
        let launch = plugin.Event.Launch { trigger: ctx.trigger, selection: ctx.selection, now_ms: ctx.now_ms }
        $NS.on(mut state, launch)
        std.hot.box_new<$NS.State>(move state)"
      fi
    fi

    if has_fails "$ON_HDR"; then
      ON_CALL="try {
                $NS.on(mut state, event)?
                plugin.UPDATE_DIRTY
            } catch {
                _ => {
                    plugin.wasm.write_error(\"plugin update failed\")
                    plugin.UPDATE_ERROR
                }
            }"
    else
      ON_CALL="$NS.on(mut state, event)
            plugin.UPDATE_DIRTY"
    fi

    cat > "$STAGE/entry/entry.blood" <<EOF
/// Generated ABI v1 WebAssembly entry shim for \`$NS\`.
namespace sb_plugin_entry

@export("plugin_abi_version")
pub fn plugin_abi_version() -> u32 {
    plugin.PLUGIN_ABI_VERSION
}

@export("plugin_init")
pub fn plugin_init(input_length: u32) -> u64 needs { plugin.wasm.HostAbi } {
    let ctx = match plugin.wasm.read_init_context(input_length) {
        .Ok(c) => c,
        .Err(message) => {
            plugin.wasm.write_error(message)
            return 0u64
        }
    }
    provide { plugin.wasm.Live } {
        $INIT_CALL
    }
}

@export("plugin_update")
pub fn plugin_update(handle: u64, input_length: u32) -> u32 needs { plugin.wasm.HostAbi } {
    let state = match std.hot.try_box_take<$NS.State>(handle) {
        .Some(st) => st,
        .None => {
            plugin.wasm.write_error("invalid plugin state handle")
            return plugin.UPDATE_ERROR
        }
    }
    let status = match plugin.wasm.read_event(input_length) {
        .Ok(event) => provide { plugin.wasm.Live } {
            $ON_CALL
        },
        .Err(message) => {
            plugin.wasm.write_error(message)
            plugin.UPDATE_ERROR
        }
    }
    std.hot.box_put<$NS.State>(handle, move state)
    status
}

@export("plugin_view")
pub fn plugin_view(handle: u64, slot_id: u32) -> u32 needs { plugin.wasm.HostAbi } {
    let state = match std.hot.try_box_take<$NS.State>(handle) {
        .Some(st) => st,
        .None => {
            plugin.wasm.write_error("invalid plugin state handle")
            return plugin.VIEW_ERROR
        }
    }
    let rendered: plugin.View = if slot_id == plugin.SLOT_MAIN { $NS.draw(state) } else { plugin.View.None }
    plugin.wasm.write_view(rendered)
    std.hot.box_put<$NS.State>(handle, move state)
    plugin.VIEW_OK
}
EOF
  elif [ -n "$SEARCH_HDR" ]; then
    if has_fails "$SEARCH_HDR"; then
      SEARCH_EXPR="try { .Ok($NS.search(q)?) } catch { _ => .Err(\"plugin search failed\") }"
    else
      SEARCH_EXPR=".Ok($NS.search(q))"
    fi
    if [ -n "$ON_ACTION_HDR" ]; then
      if has_fails "$ON_ACTION_HDR"; then
        ACTION_ARM=".Action { id, item_id } => provide { plugin.wasm.Live } { try {
                $NS.on_action(id, item_id)?
                plugin.UPDATE_UNCHANGED
            } catch {
                _ => {
                    plugin.wasm.write_error(\"plugin action failed\")
                    plugin.UPDATE_ERROR
                }
            } },"
      else
        ACTION_ARM=".Action { id, item_id } => provide { plugin.wasm.Live } {
                $NS.on_action(id, item_id)
                plugin.UPDATE_UNCHANGED
            },"
      fi
    else
      ACTION_ARM=""
    fi
    cat > "$STAGE/entry/entry.blood" <<EOF
/// Generated ABI v1 WebAssembly entry shim for stateless search plugin \`$NS\`.
namespace sb_plugin_entry

priv struct Boxed {
    query: str
    view: plugin.View
}

priv fn run_search(q: str) -> Result<plugin.View, str> needs { plugin.wasm.HostAbi } {
    provide { plugin.wasm.Live } {
        $SEARCH_EXPR
    }
}

priv fn trigger_query(trigger: plugin.Trigger) -> str {
    match trigger {
        .Command { arg, .. } => arg.clone(),
        _ => "",
    }
}

@export("plugin_abi_version")
pub fn plugin_abi_version() -> u32 {
    plugin.PLUGIN_ABI_VERSION
}

@export("plugin_init")
pub fn plugin_init(input_length: u32) -> u64 needs { plugin.wasm.HostAbi } {
    let ctx = match plugin.wasm.read_init_context(input_length) {
        .Ok(c) => c,
        .Err(message) => {
            plugin.wasm.write_error(message)
            return 0u64
        }
    }
    let q = trigger_query(ctx.trigger)
    match run_search(q) {
        .Ok(view) => std.hot.box_new<Boxed>(Boxed { query: q, view: move view }),
        .Err(message) => {
            plugin.wasm.write_error(message)
            0u64
        }
    }
}

@export("plugin_update")
pub fn plugin_update(handle: u64, input_length: u32) -> u32 needs { plugin.wasm.HostAbi } {
    let boxed = match std.hot.try_box_take<Boxed>(handle) {
        .Some(b) => b,
        .None => {
            plugin.wasm.write_error("invalid plugin state handle")
            return plugin.UPDATE_ERROR
        }
    }
    let status = match plugin.wasm.read_event(input_length) {
        .Ok(event) => match event {
            .Launch { trigger, .. } => {
                let q = trigger_query(trigger)
                match run_search(q) {
                    .Ok(v) => { boxed.query = q; boxed.view = move v; plugin.UPDATE_DIRTY }
                    .Err(m) => { plugin.wasm.write_error(m); plugin.UPDATE_ERROR }
                }
            }
            .Query { text, composing } => {
                if composing {
                    plugin.UPDATE_UNCHANGED
                } else {
                    match run_search(text) {
                        .Ok(v) => { boxed.query = text.clone(); boxed.view = move v; plugin.UPDATE_DIRTY }
                        .Err(m) => { plugin.wasm.write_error(m); plugin.UPDATE_ERROR }
                    }
                }
            }
            .Refresh { .. } => {
                let q = boxed.query.clone()
                match run_search(q) {
                    .Ok(v) => { boxed.view = move v; plugin.UPDATE_DIRTY }
                    .Err(m) => { plugin.wasm.write_error(m); plugin.UPDATE_ERROR }
                }
            }
            $ACTION_ARM
            _ => plugin.UPDATE_UNCHANGED,
        },
        .Err(message) => {
            plugin.wasm.write_error(message)
            plugin.UPDATE_ERROR
        }
    }
    std.hot.box_put<Boxed>(handle, move boxed)
    status
}

@export("plugin_view")
pub fn plugin_view(handle: u64, slot_id: u32) -> u32 needs { plugin.wasm.HostAbi } {
    let boxed = match std.hot.try_box_take<Boxed>(handle) {
        .Some(b) => b,
        .None => {
            plugin.wasm.write_error("invalid plugin state handle")
            return plugin.VIEW_ERROR
        }
    }
    if slot_id == plugin.SLOT_MAIN {
        plugin.wasm.write_view(boxed.view)
    } else {
        plugin.wasm.write_view(.None)
    }
    std.hot.box_put<Boxed>(handle, move boxed)
    plugin.VIEW_OK
}
EOF
  elif [ -n "$RUN_HDR" ]; then
    if printf '%s' "$RUN_HDR" | grep -qE 'pub[[:space:]]+fn[[:space:]]+run\([[:space:]]*\)'; then
      RUN_ARGS=""
      READ_CTX=""
    else
      RUN_ARGS="ctx"
      READ_CTX="let ctx = match plugin.wasm.read_init_context(input_length) {
        .Ok(c) => c,
        .Err(message) => {
            plugin.wasm.write_error(message)
            return 0u64
        }
    }"
    fi
    if has_fails "$RUN_HDR"; then
      RUN_BODY="try {
            $NS.run($RUN_ARGS)?
            1u64
        } catch {
            _ => {
                plugin.wasm.write_error(\"plugin run failed\")
                0u64
            }
        }"
    else
      RUN_BODY="$NS.run($RUN_ARGS)
        1u64"
    fi
    cat > "$STAGE/entry/entry.blood" <<EOF
/// Generated ABI v1 WebAssembly entry shim for instant command plugin \`$NS\`.
namespace sb_plugin_entry

@export("plugin_abi_version")
pub fn plugin_abi_version() -> u32 {
    plugin.PLUGIN_ABI_VERSION
}

@export("plugin_init")
pub fn plugin_init(input_length: u32) -> u64 needs { plugin.wasm.HostAbi } {
    let _ = input_length
    $READ_CTX
    provide { plugin.wasm.Live } {
        $RUN_BODY
    }
}

@export("plugin_update")
pub fn plugin_update(_handle: u64, _input_length: u32) -> u32 {
    plugin.UPDATE_UNCHANGED
}

@export("plugin_view")
pub fn plugin_view(_handle: u64, _slot_id: u32) -> u32 needs { plugin.wasm.HostAbi } {
    plugin.wasm.write_view(.None)
    plugin.VIEW_OK
}
EOF
  else
    echo "build-plugin.sh: $NS must define pub fn run, pub fn search, or pub fn on + pub fn draw" >&2
    exit 1
  fi

  TARGET_PKG="sb-plugin-entry"
fi

mkdir -p "$(dirname "$OUT")"
cd "$STAGE"
if [ "$RUN_GUEST_TESTS" = 1 ]; then
  TESTS=()
  while IFS= read -r f; do
    TESTS+=("$f")
  done < <(find guest -type f -name '*_tests.blood' | sort)
  if [ "${#TESTS[@]}" -eq 0 ]; then
    echo "build-plugin.sh: --test requires at least one guest *_tests.blood file" >&2
    exit 1
  fi
  "$BLOOD" --db "$STAGE/.blood/store" test "${TESTS[@]}" "$PROFILE_FLAG"
fi
env -u BLOOD_CPU "$BLOOD" --db "$STAGE/.blood/store" build "$TARGET_PKG" \
  --target wasm32-unknown-unknown --emit cdylib -o "$OUT" "$PROFILE_FLAG"
