#!/bin/sh
# 日志模块的跨平台分支必须先在 docs/LOG-PLATFORM-MATRIX.md 登记。
#
# 判据：把日志源码里所有 `#if defined(X)` 的 X 抓出来，剔除"肯定不是操作系统"的一类
# （编译器、架构、特性宏、UVPP_ 前缀），剩下的每一个都必须在矩阵里出现过。这样将来有人加
# `#if defined(__FreeBSD__)` / `__OHOS__` 而不登记，CI 立刻红——枚举 OS 宏的黑名单做不到这点。
set -eu
root_dir=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
doc="$root_dir/docs/LOG-PLATFORM-MATRIX.md"
[ -f "$doc" ] || { echo "FAIL: $doc 不存在"; exit 1; }

srcs="$root_dir/src/observability/log_sinks.cc $root_dir/src/observability/log_archive.h"
for f in "$root_dir"/include/uvpp/observability/log*.h; do srcs="$srcs $f"; done

# 非操作系统的宏：编译器 / 架构 / libc 特性 / 标准特性。
non_os='__GNUC__|__clang__|_MSC_VER|__cplusplus|__x86_64__|__i386__|__arm__|__aarch64__|__ELF__|_M_X64|_M_IX86|MADV_POPULATE_WRITE'

macros=$(grep -ohE 'defined\([A-Za-z_0-9]+\)' $srcs | sed 's/defined(//;s/)//' \
         | grep -vE "^($non_os)$" | grep -vE '^UVPP_' | sort -u)

fail=0
if [ -z "$macros" ]; then
  echo "FAIL: 没抓到任何平台宏，检查逻辑可能失效"
  exit 1
fi
for m in $macros; do
  if ! grep -q -- "$m" "$doc"; then
    echo "FAIL: 日志源码用到平台宏 '$m'，但 $doc 里没有登记"
    fail=1
  fi
done

rows=$(grep -cE '^\| [0-9]+ \| ' "$doc" || true)
if [ "$rows" -ne 13 ]; then
  echo "FAIL: 矩阵应有 13 条行为轴，实际 $rows 条"
  fail=1
fi

bad=$(grep -nE '^\| [0-9]+ \| ' "$doc" | grep -E '\|[[:space:]]*\|' || true)
if [ -n "$bad" ]; then
  echo "FAIL: 这些轴有空单元格："
  echo "$bad"
  fail=1
fi

if [ "$fail" -eq 0 ]; then
  echo "ok: 平台宏 $(echo $macros) 全部已登记，$rows 条轴无空列"
else
  exit 1
fi
