#!/bin/zsh

# add-gif.sh - Import one or more GIFs, extract frames, and generate a C header
# Usage examples:
#   ./add-gif.sh assets/cat.gif
#   ./add-gif.sh --fps 12 --size 240 assets/cat.gif assets/dog.gif
#   ./add-gif.sh --name myanim --fps 15 assets/myanim.gif

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname "$0")" && pwd)
REPO_ROOT="$SCRIPT_DIR"

# Defaults
FPS=12
SIZE=240
NAME=""

print_usage() {
  echo "Usage: $0 [--fps N] [--size N] [--name NAME] <gif> [gif2 ...]" >&2
}

# Parse flags
ARGS=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    --fps)
      FPS="$2"; shift 2 ;;
    --size)
      SIZE="$2"; shift 2 ;;
    --name)
      NAME="$2"; shift 2 ;;
    -h|--help)
      print_usage; exit 0 ;;
    --) shift; break ;;
    -*) echo "Unknown option: $1" >&2; print_usage; exit 1 ;;
    *) ARGS+=("$1"); shift ;;
  esac
done

if [[ ${#ARGS[@]} -eq 0 ]]; then
  print_usage; exit 1
fi

# Dependencies
command -v ffmpeg >/dev/null 2>&1 || { echo "ffmpeg is required" >&2; exit 1; }
command -v node >/dev/null 2>&1 || { echo "node is required" >&2; exit 1; }

TEST_CLI="$REPO_ROOT/components/firefly-scene/tools/lib/test-cli"
if [[ ! -f "$TEST_CLI" ]]; then
  echo "Cannot find scene tool: $TEST_CLI" >&2
  echo "Ensure submodules are initialized: git submodule update --init --recursive" >&2
  exit 1
fi

IMAGES_DIR="$REPO_ROOT/main/images"
mkdir -p "$IMAGES_DIR"

for GIF in "${ARGS[@]}"; do
  if [[ ! -f "$GIF" ]]; then
    echo "File not found: $GIF" >&2; exit 1
  fi

  BASENAME=$(basename "$GIF")
  STEM=${BASENAME%.*}
  USE_NAME="$STEM"
  if [[ -n "$NAME" ]]; then
    USE_NAME="$NAME"
  fi

  FRAMES_DIR="$REPO_ROOT/assets/${USE_NAME}_frames"
  OUT_H="$IMAGES_DIR/video-${USE_NAME}.h"

  echo "[*] Extracting frames: $GIF -> $FRAMES_DIR (fps=$FPS, size=${SIZE}x${SIZE})"
  mkdir -p "$FRAMES_DIR"
  rm -f "$FRAMES_DIR"/*.png
  ffmpeg -y -i "$GIF" -vf "fps=${FPS},scale=${SIZE}:${SIZE}:flags=lanczos,format=rgba" "$FRAMES_DIR/${USE_NAME}_%03d.png" >/dev/null 2>&1

  COUNT=$(ls "$FRAMES_DIR"/${USE_NAME}_*.png 2>/dev/null | wc -l | tr -d ' ')
  if [[ "$COUNT" -eq 0 ]]; then
    echo "No frames extracted. Is the GIF valid?" >&2; exit 1
  fi

  echo "[*] Generating header: $OUT_H (${COUNT} frames)"
  : > "$OUT_H"
  i=0
  for f in "$FRAMES_DIR"/${USE_NAME}_*.png; do
    TAG="${USE_NAME}_$i"
    node "$TEST_CLI" --rgba "$f" --tag "$TAG" >> "$OUT_H"
    i=$((i+1))
  done

  echo "[*] Done: $OUT_H"
  echo ""
  echo "Include in your source:"
  echo "  #include \"images/video-${USE_NAME}.h\""
  echo ""
  echo "Add a gallery case and frames array (example):"
  echo "  const size_t frameCount = ${COUNT};"
  echo "  uint32_t frame = (ticks() / $((1000 / FPS)) ) % frameCount;"
  echo "  const uint16_t *frames[] = {"
  idx=0
  while [[ $idx -lt $COUNT ]]; do
    if [[ $idx -eq $((COUNT-1)) ]]; then
      echo "      image_${USE_NAME}_$idx"
    else
      echo "      image_${USE_NAME}_$idx,"
    fi
    idx=$((idx+1))
  done
  echo "  };"
  echo "  ffx_sceneImage_setData(state->image, frames[frame], sizeof(image_${USE_NAME}_0));"
  echo ""
done

echo "All GIFs processed."


