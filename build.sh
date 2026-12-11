#!/bin/sh
# Builds engine, CLI, tests, the plugin (Linux VST3) and tools inside the tonebox-dev container.
cd "$(dirname "$0")"
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD":/src -w /src tonebox-dev sh -c \
  'cmake -S . -B build -G Ninja >/dev/null && cmake --build build ${1:+--target $1} 2>&1 | grep -E "error|FAILED|warning: unused" | head -40; cmake --build build ${1:+--target $1} >/dev/null 2>&1 && echo "build ok"' sh "$1"
