#!/usr/bin/env bash
#
# mayhem/test.sh — run agoo's functional tests (everything is built by mayhem/build.sh).
#
# 1) Upstream's own suite: the minitest scripts test/tests.sh runs, each in its own Ruby process
#    (each starts an Agoo server, which can only happen once per process), against the gem's C
#    extension built with upstream's `ruby extconf.rb && make`. The servers listen on
#    localhost/127.0.0.1 only, so the suite runs offline.
#    Excluded: test/domain_test.rb — upstream's tests.sh does not run it either.
# 2) mayhem/selftest/agoo_selftest.c, an extra known-answer test of the Ruby-free core the fuzz
#    targets link: JSON/SDL/query round-trips with exact expected output, GraphQL evaluation
#    results, and a live server answering static, 404, path traversal and GraphQL requests.
set -uo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH
: "${MAYHEM_JOBS:=$(nproc)}"
: "${SRC:=/mayhem}"
cd "$SRC"

emit_ctrf() {
  local tool="$1" passed="$2" failed="$3" skipped="${4:-0}" pending="${5:-0}" other="${6:-0}"
  local tests=$(( passed + failed + skipped + pending + other ))
  cat > "${CTRF_REPORT:-$SRC/ctrf-report.json}" <<JSON
{
  "results": {
    "tool": { "name": "$tool" },
    "summary": {
      "tests": $tests,
      "passed": $passed,
      "failed": $failed,
      "pending": $pending,
      "skipped": $skipped,
      "other": $other
    }
  }
}
JSON
  printf 'CTRF {"results":{"tool":{"name":"%s"},"summary":{"tests":%d,"passed":%d,"failed":%d,"pending":%d,"skipped":%d,"other":%d}}}\n' \
    "$tool" "$tests" "$passed" "$failed" "$pending" "$skipped" "$other"
  [ "$failed" -eq 0 ]
}

passed=0 failed=0 skipped=0

# --- 1) upstream's Ruby suite (the scripts and order of test/tests.sh) ---
UPSTREAM_TESTS="log_test static_test base_handler_test rack_handler_test hijack_test bind_test
  graphql_test graphql_error_test early_hints_test"
ext="$SRC/mayhem/build/ruby/agoo/agoo.so"
if ! command -v ruby >/dev/null || [ ! -f "$ext" ]; then
  echo "missing ruby or $ext — mayhem/Dockerfile and mayhem/build.sh should provide them" >&2
  failed=$((failed + 1))
else
  for t in $UPSTREAM_TESTS; do
    echo "----- $t.rb -----"
    # Each script ends with Agoo::shutdown, whose C exit(0) skips Ruby's stdout flush (and sets
    # the exit status to 0 whatever the result), so make stdout unbuffered and read minitest's
    # summary line instead of the exit status.
    out="$(cd "$SRC/test" && RUBYLIB="$SRC/mayhem/build/ruby:$SRC/lib" timeout 300 \
           ruby -e '$stdout.sync = $stderr.sync = true; load ARGV.shift' "./$t.rb" 2>&1)"
    printf '%s\n' "$out"
    sum="$(grep -E '^[0-9]+ runs, [0-9]+ assertions, [0-9]+ failures, [0-9]+ errors, [0-9]+ skips' <<<"$out" | tail -1)"
    if [ -z "$sum" ]; then
      echo "FAIL $t: no minitest summary (crashed or hung)"
      failed=$((failed + 1))
      continue
    fi
    read -r runs _ _ _ f _ e _ sk _ <<<"$sum"
    passed=$((passed + runs - f - e - sk))
    failed=$((failed + f + e))
    skipped=$((skipped + sk))
  done
fi

# --- 2) the C self-test of the Ruby-free core ---
runner="$SRC/mayhem/build/test/agoo_selftest"
if [ ! -x "$runner" ]; then
  echo "missing $runner — mayhem/build.sh should have built it" >&2
  failed=$((failed + 1))
else
  out="$(timeout 120 "$runner" 2>&1)"
  rc=$?
  printf '%s\n' "$out"
  p=$(grep -c '^PASS ' <<<"$out" || true)
  f=$(grep -c '^FAIL ' <<<"$out" || true)
  # The runner must finish, exit cleanly and agree with its own summary line.
  if ! grep -qx "SUMMARY passed=$p failed=$f" <<<"$out" || [ "$rc" -ne 0 ]; then
    [ "$f" -gt 0 ] || f=1
  fi
  passed=$((passed + p))
  failed=$((failed + f))
fi

emit_ctrf agoo-minitest+selftest "$passed" "$failed" "$skipped"
