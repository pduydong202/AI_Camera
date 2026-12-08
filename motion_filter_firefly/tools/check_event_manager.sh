#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
temporary_dir=$(mktemp -d)
trap 'rm -rf -- "$temporary_dir"' EXIT
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -I include \
    tests/test_event_manager.cpp src/event_manager.cpp -o "$temporary_dir/test_event_manager"
"$temporary_dir/test_event_manager"
