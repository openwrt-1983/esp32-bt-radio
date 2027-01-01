#!/usr/bin/env bash
# 上传板级改动到自己的仓库（openwrt-1983/esp32-bt-radio）
# 规矩：每次改完必须执行本脚本；官方 trip5/ehRadio 只作只读 upstream，永不推送。
# 只上传 myesp32/ 下的板级内容（不含 out/、.build/、apk/、参考资料/、token）。
#
# 用法：
#   ./上传仓库.sh                 # 有改动则提交并推送
#   ./上传仓库.sh "提交说明"      # 指定提交说明
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
TOKEN_FILE="/mnt/sdb1/esp32/私人配置/github-token-勿外传.txt"
REMOTE_URL="https://github.com/openwrt-1983/esp32-bt-radio.git"

MSG="${1:-板级适配 esp32_wroom_32u 更新 $(date +%F\ %H:%M)}"

cd "$REPO_ROOT"

# 1. 提交工作区改动（只加 myesp32/，排除规则在 .git/info/exclude）
git add -A myesp32
if git diff --cached --quiet; then
  echo "[上传] 无新改动需要提交"
else
  git commit -q -m "$MSG"
  echo "[上传] 已提交: $(git log --oneline -1)"
fi

# 2. 拆出仅含 myesp32/ 内容的板级分支（避开官方 .github/workflows，token 无 workflow scope）
git branch -D board-main >/dev/null 2>&1 || true
git subtree split --prefix=myesp32 -b board-main >/dev/null 2>&1
echo "[上传] 板级快照: $(git log --oneline -1 board-main)"

# 3. 从私人配置临时读取 token（不落盘、不进 git config）
TOKEN="$(grep -A3 'esp32-bt-radio' "$TOKEN_FILE" 2>/dev/null | awk '/^token/{print $2; exit}')"
if [ -z "${TOKEN:-}" ]; then
  echo "[上传] 未找到 esp32-bt-radio 的 token，请检查 $TOKEN_FILE" >&2
  exit 1
fi

git push --quiet "https://x-access-token:${TOKEN}@github.com/openwrt-1983/esp32-bt-radio.git" board-main:main
echo "[上传] 成功 -> $REMOTE_URL (main)"
echo "[提醒] 回复用户时说明：本次改动是增量编译(./build.sh) 还是全量编译(./build_full.sh)"
