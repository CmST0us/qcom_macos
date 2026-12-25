#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

KERNELCACHE="${1:-$IPSW_DIR/kernelcache.decompressed}"
[ -f "$KERNELCACHE" ] || die "未找到 kernelcache: $KERNELCACHE"

log "构建 Q8B XNU 12377.121.6 内核与预链接镜像"
(cd "$UNIXNU_DIR" && ./unixnu build kernel -D "$BOARD_DIR" --kernelcache "$KERNELCACHE")

PRELINK_LOG="$UNIXNU_WORK/logs/prelink.log"
[ -f "$PRELINK_LOG" ] || die "缺少 prelink.log: $PRELINK_LOG"
cat "$PRELINK_LOG"
grep -q "0 conflicts" "$PRELINK_LOG" || die "prelink.log 存在符号冲突"
grep -q "unresolved closure references: 0; stubbed functions: 0" "$PRELINK_LOG" || die "prelink.log 存在未解析或桩化引用"
shasum -a 256 "$UNIXNU_WORK/kernel/kernel.macho"
