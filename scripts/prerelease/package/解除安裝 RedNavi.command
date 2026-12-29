#!/bin/bash
set -eu
cd "$(dirname "$0")"
printf '%s\n' 'RedNavi Tahoe · RX 7600' '先預覽 /Library 變更。本啟動器不修改 EFI。請自行核對 OpenCore 和救援開機碟。'
/bin/bash ./uninstall.sh --dry-run
read -r -p "確認要解除安裝？輸入 YES 繼續，其他輸入取消。 " reply
[ "$reply" = YES ] || exit 0
sudo /bin/bash ./uninstall.sh
read -r -p "按 Enter 關閉。" _
