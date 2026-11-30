#!/bin/sh
# 一键启动入口：切换到项目目录，使用指定配置启动。
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$script_dir"

if [ "$#" -gt 1 ]; then
    echo "usage: $0 [config-path]" >&2
    exit 1
fi

config_path=${1:-./config/config.yaml}

if [ ! -x ./ai_stream_demo ]; then
    echo "ai_stream_demo is missing or not executable in $script_dir" >&2
    exit 1
fi

if [ ! -f "$config_path" ]; then
    echo "config is missing: $config_path" >&2
    exit 1
fi

exec ./ai_stream_demo --config "$config_path"
