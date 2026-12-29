#!/usr/bin/env bash
cd "$(dirname "$0")" || exit 1
bash ./status.sh
echo ""
read -r -p "按 Enter 鍵關閉此視窗..." _
