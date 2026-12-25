#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOCS="$ROOT/docs"

if ! command -v pdflatex >/dev/null 2>&1; then
  echo "pdflatex is required. Install a TeX Live distribution first." >&2
  exit 1
fi

# Keep LaTeX auxiliary files out of the source tree and final archive.
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

cd "$DOCS"
pdflatex -interaction=nonstopmode -halt-on-error \
  -output-directory="$BUILD_DIR" Memory_Allocator_Report.tex >/dev/null
pdflatex -interaction=nonstopmode -halt-on-error \
  -output-directory="$BUILD_DIR" Memory_Allocator_Report.tex >/dev/null
cp "$BUILD_DIR/Memory_Allocator_Report.pdf" \
   "$DOCS/Memory_Allocator_Report.pdf"

echo "Built: $DOCS/Memory_Allocator_Report.pdf"
