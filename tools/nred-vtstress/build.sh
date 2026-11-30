#!/bin/bash
# 构建 vtstress（仅 macOS）
set -e
cd "$(dirname "$0")"
clang -O2 -fobjc-arc -o vtstress vtstress.m \
    -framework Foundation -framework AVFoundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo
echo "built: $(pwd)/vtstress"
