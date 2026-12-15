#!/bin/bash
# Run from a clone with previously verified dependency trees. No network.
set -euo pipefail
cd "$(dirname "$0")/.."
: "${JUCE_SOURCE:?Absolute path to JUCE 9.0.2 is required}"
: "${JSON_SOURCE:?Absolute path to nlohmann_json 3.12.0 is required}"
[[ "$JUCE_SOURCE" = /* && "$JSON_SOURCE" = /* ]]
test -d "$JUCE_SOURCE/modules/juce_core"
test -f "$JSON_SOURCE/include/nlohmann/json.hpp"
grep -q 'project(nlohmann_json VERSION 3.12.0 ' "$JSON_SOURCE/CMakeLists.txt"
test "$(git -C "$JUCE_SOURCE" rev-parse HEAD)" = 72782788ce18c2d4d760b28e0921d6ffc6431102
test -z "$(git -C "$JUCE_SOURCE" --no-optional-locks status --porcelain --untracked-files=no)"
build=$(mktemp -d "$PWD/build-verify-XXXXXX")
echo "Verification directory $build"
git rev-parse HEAD
cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DVITADAW_BUILD_BENCHMARKS=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DVITADAW_HERITAGE_BUNDLE="${VITADAW_HERITAGE_BUNDLE:-}" \
    -DFETCHCONTENT_SOURCE_DIR_JUCE="$JUCE_SOURCE" \
    -DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON="$JSON_SOURCE"
cmake --build "$build" --parallel "${JOBS:-4}"
ctest --test-dir "$build" --output-on-failure -j 3
bin="$build/vitadaw_app_artefacts/Release/VitaDAW.app/Contents/MacOS"
shasum -a 256 "$bin/VitaDAW" "$bin/vitadaw_plugin_host"
cp "$bin/VitaDAW" "$build/check-views"
cmp "$build/check-views" "$bin/VitaDAW"
"$build/check-views" --check-ui
