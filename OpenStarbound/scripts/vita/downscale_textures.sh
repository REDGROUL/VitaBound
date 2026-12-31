#!/usr/bin/env bash
set -euo pipefail

# Downscale oversized PNG textures for low-memory Vita builds.
# Usage:
#   scripts/vita/downscale_textures.sh <assets-dir> [min-bytes] [scale]
# Example:
#   scripts/vita/downscale_textures.sh ./assets 1048576 0.5
#
# min-bytes: only PNGs larger than this on disk are resized (default: 1048576 = 1MB)
# scale: resize factor (default: 0.5)
#
# IMPORTANT: meant for an UNPACKED assets directory (not packed.pak).
# Skips PNGs that have a matching .frames file to avoid breaking spritesheets/animations.

dir=${1:?usage: $0 <assets-dir> [min-bytes] [scale]}
min_bytes=${2:-1048576}
scale=${3:-0.5}

if ! command -v ffmpeg >/dev/null 2>&1; then
  echo "ffmpeg is required" >&2
  exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

count=0
skipped=0
while IFS= read -r -d '' f; do
  size=$(stat -c%s "$f")
  if [ "$size" -lt "$min_bytes" ]; then
    skipped=$((skipped+1))
    continue
  fi

  # Skip sprites with frame metadata (would break animation/layout).
  base="${f%.png}"
  if [ -f "${base}.frames" ] || [ -f "${f}.frames" ]; then
    echo "skip (frames): $f" >&2
    skipped=$((skipped+1))
    continue
  fi

  out="$tmp/out.png"
  if ! ffmpeg -v error -y -i "$f" -vf "scale=iw*${scale}:ih*${scale}:flags=neighbor" -pix_fmt rgba "$out"; then
    echo "skip (ffmpeg): $f" >&2
    skipped=$((skipped+1))
    continue
  fi

  if [ -s "$out" ]; then
    mv "$out" "$f"
    count=$((count+1))
    echo "downscaled: $f ($size bytes)"
  fi
done < <(find "$dir" -type f -name '*.png' -print0)

echo "done: downscaled=$count skipped=$skipped"
