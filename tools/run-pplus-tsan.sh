#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -f "$out/pplus-tests" "$out/intrin.h"; rmdir "$out"' EXIT
cat > "$out/intrin.h" <<'EOF'
#pragma once
#include <cpuid.h>
#undef __cpuid
inline void __cpuid(int* data, int leaf) {
    __cpuid_count(leaf, 0, data[0], data[1], data[2], data[3]);
}
#define _XCR_XFEATURE_ENABLED_MASK 0
EOF
"${CXX:-g++}" -std=c++23 -O1 -g -fsanitize=thread -fno-omit-frame-pointer -no-pie -pthread -Iinclude \
    -I"$out" -include variant -mavx2 tests/core/{ExternalState,PapyrusCalls,Dispatcher,Scheduler}Tests.cpp \
    src/runtime/{ClockService,Dispatcher,ControlExecutor}.cpp \
    src/core/{location,numeric,reputation,time}/*.cpp src/core/persistence/StateCodec.cpp \
    src/integrations/{PapyrusCalls,SexLabPPlus,ExternalState,ExternalMods,DeviousDevices,ProviderCollectors}.cpp \
    src/core/gameplay/AnimationClassifier.cpp -lCatch2Main -lCatch2 -o "$out/pplus-tests"
export TSAN_OPTIONS="halt_on_error=1${TSAN_OPTIONS:+:$TSAN_OPTIONS}"
runner=()
if [[ ${TSAN_SETARCH:-0} == 1 ]]; then runner=(setarch "$(uname -m)" -R); fi
for ((i=0; i<${TSAN_RUNS:-1}; ++i)); do
    "${runner[@]}" "$out/pplus-tests" "$@"
done
