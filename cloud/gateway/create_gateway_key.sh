#!/bin/bash
# 创建 S9 桌宠网关专用 AstrBot API 密钥（chat 权限，可随时吊销）。
# 用法：在服务器上执行，面板用户名/密码只从环境变量或交互输入读取，不写入仓库：
#   ASTRBOT_USER=astrbot ASTRBOT_PASSWORD='***' bash create_gateway_key.sh
#   或直接 bash create_gateway_key.sh（会提示输入密码，不回显）
set -euo pipefail

BASE="${ASTRBOT_BASE:-http://127.0.0.1:6185}"
USERNAME="${ASTRBOT_USER:-astrbot}"
if [[ -z "${ASTRBOT_PASSWORD:-}" ]]; then
  read -r -s -p "AstrBot 面板密码（${USERNAME}）: " ASTRBOT_PASSWORD
  echo
fi
if [[ -z "${ASTRBOT_PASSWORD:-}" ]]; then
  echo "缺少 ASTRBOT_PASSWORD" >&2
  exit 1
fi
COOKIE_JAR="$(mktemp /tmp/astrbot_cookies.XXXXXX)"
trap 'rm -f "$COOKIE_JAR"' EXIT

LOGIN_BODY=$(
  AB_USER="$USERNAME" AB_PASS="$ASTRBOT_PASSWORD" python3 - <<'PY'
import json
import os

print(json.dumps({
    "username": os.environ["AB_USER"],
    "password": os.environ["AB_PASS"],
    "trust_device_flag": True,
}))
PY
)

echo "== login =="
LOGIN_RESP=$(curl -s -c "$COOKIE_JAR" -X POST "$BASE/api/auth/auth/login" \
  -H "Content-Type: application/json" \
  --data-binary "$LOGIN_BODY")
echo "$LOGIN_RESP" | head -c 300
echo ""

echo "== create key =="
KEY_RESP=$(curl -s -b "$COOKIE_JAR" -X POST "$BASE/api/api-keys" \
  -H "Content-Type: application/json" \
  -d '{"name":"s9-pet-gateway","scopes":["chat"],"expires_in_days":3650}')
echo "$KEY_RESP"
echo "把返回的 abk_ 密钥填入服务器 /opt/pet_gateway/config.json（chmod 600），不要提交到仓库。"
