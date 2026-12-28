#!/usr/bin/env bash
set -euo pipefail

# Builds dkaraush/tinyasr C API static library (libtinyasr.a) and copies
# header + static archive into vendor/.
# Pinned to b73ffea2 (API v8 with built-in multi-language auto-detection).

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TINYASR_REPO="${TINYASR_REPO:-https://github.com/dkaraush/tinyasr.git}"
TINYASR_REV="${TINYASR_REV:-b73ffea2}"

if ! command -v cargo >/dev/null 2>&1; then
  echo "error: cargo (Rust toolchain) is required to build libtinyasr.a" >&2
  exit 1
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

git clone --quiet "$TINYASR_REPO" "$TMP_DIR/tinyasr"
git -C "$TMP_DIR/tinyasr" checkout --quiet "$TINYASR_REV"
cargo build --manifest-path "$TMP_DIR/tinyasr/Cargo.toml" --release --features c-api

mkdir -p "$ROOT_DIR/vendor/lib" "$ROOT_DIR/vendor/include"
cp "$TMP_DIR/tinyasr/target/release/libtinyasr.a" "$ROOT_DIR/vendor/lib/libtinyasr.a"
cp "$TMP_DIR/tinyasr/include/tinyasr.h" "$ROOT_DIR/vendor/include/tinyasr.h"

echo "Built vendor/lib/libtinyasr.a ($(du -h "$ROOT_DIR/vendor/lib/libtinyasr.a" | cut -f1))"
