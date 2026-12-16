#!/usr/bin/env bash
#
# mayhem/build.sh — build agoo's Ruby-free C core (ext/agoo) and the fuzz harnesses.
#
# agoo is a Ruby gem whose C extension (ext/agoo) holds the whole HTTP/WebSocket/GraphQL
# server. Only the Ruby binding files include ruby.h; everything else is plain C and links
# into a closed set, so it is built here directly with the flags extconf.rb uses
# (-DPLATFORM_LINUX -std=gnu11 -D_POSIX_SOURCE -D_GNU_SOURCE + the have_header defines).
# TLS (HAVE_OPENSSL_SSL_H) is left out: after decryption the same HTTP parser runs.
#
#   1) the core, sanitized    -> mayhem/build/fuzz/libagoo_core.a
#   2) each harness, twice    -> /mayhem/<fuzzer> and /mayhem/<fuzzer>-standalone
#   3) the core, normal flags -> mayhem/build/test/agoo_selftest (run by mayhem/test.sh)
#   4) the gem's C extension, upstream's own build (`ruby extconf.rb && make`, normal flags)
#      -> mayhem/build/ruby/agoo/agoo.so, which upstream's Ruby suite (test/tests.sh) loads
set -euo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
: "${COVERAGE_FLAGS=}"
: "${SRC:=/mayhem}"
export SANITIZER_FLAGS DEBUG_FLAGS CC CXX LIB_FUZZING_ENGINE MAYHEM_JOBS COVERAGE_FLAGS

cd "$SRC"
CORE="$SRC/ext/agoo"
OUT="$SRC/mayhem/build"     # gitignored by upstream's `build/` rule
DEFS="-DPLATFORM_LINUX -std=gnu11 -D_POSIX_SOURCE -D_GNU_SOURCE -DHAVE_STDATOMIC_H -DHAVE_SYS_EPOLL_H"
# The Ruby binding files (they include ruby.h and need a Ruby VM).
RUBY_FILES=" agoo.c request.c rgraphql.c rhook.c rserver.c rupgraded.c rlog.c rresponse.c error_stream.c early_hints.c rack_logger.c "

core_sources() {
  local f
  for f in "$CORE"/*.c; do
    case "$RUBY_FILES" in *" $(basename "$f") "*) continue ;; esac
    echo "$f"
  done
}

# build_core <objdir> <cflags...>: compile the core into <objdir>/libagoo_core.a
build_core() {
  local dir="$1"; shift
  local flags="$*"
  mkdir -p "$dir"
  rm -f "$dir"/*.o "$dir/libagoo_core.a"
  core_sources | xargs -P "$MAYHEM_JOBS" -I{} sh -c \
    'f="$1"; shift; exec '"$CC"' "$@" -c "$f" -o "'"$dir"'/$(basename "${f%.c}").o"' _ {} $DEFS $flags
  ar rcs "$dir/libagoo_core.a" "$dir"/*.o
}

# 1) the sanitized core
# -fsanitize=fuzzer-no-link: SanCov on the core itself, not only on the harness TU.
build_core "$OUT/fuzz" $SANITIZER_FLAGS $DEBUG_FLAGS -O1 -fsanitize=fuzzer-no-link

$CC $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.c" -o "$OUT/fuzz/lsan_off.o"

# 2) harnesses: <name>:<source>[:<extra cflags>]
HARNESSES=(
  "fuzz_http:fuzz_http.c:"
  "fuzz_graphql_http:fuzz_http.c:-DFUZZ_GRAPHQL_POST"
  "fuzz_websocket:fuzz_http.c:-DFUZZ_WEBSOCKET"
  "fuzz_gql_doc:fuzz_gql_doc.c:"
  "fuzz_gql_sdl:fuzz_gql_sdl.c:"
  "fuzz_gql_json:fuzz_gql_json.c:"
)
for h in "${HARNESSES[@]}"; do
  IFS=: read -r name src extra <<<"$h"
  common=($DEFS $extra -I"$CORE" -I"$SRC/mayhem/harnesses" "$SRC/mayhem/harnesses/$src"
          "$OUT/fuzz/lsan_off.o" "$OUT/fuzz/libagoo_core.a" -lpthread -lm)
  $CC $SANITIZER_FLAGS $DEBUG_FLAGS -O1 $LIB_FUZZING_ENGINE "${common[@]}" -o "$SRC/$name"
  $CC $SANITIZER_FLAGS $DEBUG_FLAGS -O1 -fsanitize=fuzzer-no-link "$STANDALONE_FUZZ_MAIN" "${common[@]}" -o "$SRC/$name-standalone"
done

# 3) the self-test, with normal flags
build_core "$OUT/test" -O2 $COVERAGE_FLAGS
$CC $DEFS -O2 $COVERAGE_FLAGS -I"$CORE" -I"$SRC/mayhem/harnesses" "$SRC/mayhem/selftest/agoo_selftest.c" \
  "$OUT/test/libagoo_core.a" -lpthread -lm -o "$OUT/test/agoo_selftest"

# 4) the gem's C extension, the way upstream's CI builds it (`cd ext/agoo && ruby extconf.rb && make`),
# out of tree so the source stays clean. lib/agoo.rb does `require 'agoo/agoo'`, so the .so lives in
# build/ruby/agoo and test.sh puts build/ruby on RUBYLIB (upstream's tests put ext/ on $:).
command -v ruby >/dev/null || { echo "ruby is missing — mayhem/Dockerfile installs ruby-dev" >&2; exit 1; }
mkdir -p "$OUT/ruby/agoo"
(cd "$OUT/ruby/agoo" && CC="$CC" ruby "$CORE/extconf.rb" && make -j"$MAYHEM_JOBS")
