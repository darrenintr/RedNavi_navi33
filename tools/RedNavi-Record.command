#!/bin/zsh
# SPDX-License-Identifier: BSD-3-Clause
set -eu
cd "${0:A:h:h}"
make -s build/Release/rn_record
mkdir -p "$HOME/Movies"
movie="$HOME/Movies/RedNavi $(date '+%Y-%m-%d %H.%M.%S').mov"
echo "準備錄製主螢幕上的所有視窗，不含游標及聲音。回到此視窗按 Return 即可停止並儲存。"
exec build/Release/rn_record "$movie"
