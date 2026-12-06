#!/usr/bin/env bash
# docs/build_report.sh — docs/report.md -> report.pdf in the root of the repository.
# Needs pandoc and pdflatex (not needed to build or run the programs).
#   bash docs/build_report.sh
set -eu
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
# Some TeX installs lack footnote.sty, which pandoc's template loads; a stub is enough.
kpsewhich footnote.sty >/dev/null || printf '\\ProvidesPackage{footnote}\n\\newcommand{\\makesavenoteenv}[2][]{}\n' >"$T/footnote.sty"
TEXINPUTS="$T:" pandoc docs/report.md -o report.pdf --pdf-engine=pdflatex -V fontenc=OT1
pdfinfo report.pdf 2>/dev/null | grep Pages || true
