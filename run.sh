#!/bin/sh
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$script_dir"

if [ ! -x ./ai_stream_demo ]; then
    echo "ai_stream_demo is missing or not executable in $script_dir" >&2
    exit 1
fi

if [ ! -f ./config/config.yaml ]; then
    echo "default config is missing: ./config/config.yaml" >&2
    exit 1
fi

exec ./ai_stream_demo --config ./config/config.yaml
