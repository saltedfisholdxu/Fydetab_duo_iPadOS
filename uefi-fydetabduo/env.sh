#!/bin/bash
_here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
export UEFI_FYDETABDUO_ROOT="$_here"
if [ -f "$_here/.env" ]; then set -a; . "$_here/.env"; set +a; fi
if [ -n "${CLANG_BIN:-}" ]; then export CLANGDWARF_BIN="${CLANGDWARF_BIN:-$CLANG_BIN}"; fi
export RK3588_COMMON="${RK3588_COMMON:-$_here/../refs/UniXNU-rk3588-common}"
export RK3588_BOARD_TOOLS="$RK3588_COMMON/tools/board"
