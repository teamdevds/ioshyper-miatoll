#!/bin/sh
# tools/cache-pin.sh KEY: pin the stage cache's key to KEY for the sources as they are now (Makefile: IOS_CACHE_PIN).
# Only after an edit of src/compiler.cpp or include/hakios-metal/*.hpp that changes no compiled stage -- the lookup, a
# message -- and KEY the key those stages were made under (the generation in their names comes from it; a build's
# strings: `grep -ao` the 24 hex digits beside HAKIOS_METAL_CACHE_BUILD's use). The next edit of those files lapses it.
# Run from components/metal/plugin, with the build's XNUDEPS and IOS_ARCH, as metal.sh runs make.
set -e
[ -n "$1" ] || { sed -n '2,6p' "$0" >&2; exit 2; }
libs=$(make -s -f /dev/stdin print <<'MK'
include tools/compiler.mk
print:
	@echo $(wildcard $(filter %.a,$(HAKIOS_METAL_IOS_MESA_LIBS)))
MK
)
# shellcheck disable=SC2086  # (a list of archives)
sources=$(cat src/compiler.cpp include/hakios-metal/*.hpp $libs 2>/dev/null | (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-24)
echo "$1 $sources" > tools/cache-pin
echo "tools/cache-pin: $1 for sources $sources"
