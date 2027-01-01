#!/bin/sh
# Static checks on benchmarks/log_budgets.tsv, so a broken budget file fails in a
# second instead of silently disabling the gate (an empty or mistyped table makes
# every scenario report "no baseline", which looks exactly like a pass).
set -e
FILE=${1:-benchmarks/log_budgets.tsv}

[ -f "$FILE" ] || { echo "missing $FILE" >&2; exit 1; }

fail() { echo "budgets: $1" >&2; exit 1; }

# Every non-comment line must be exactly four tab separated fields.
awk -F'\t' '
  /^#/ || NF == 0 { next }
  NF != 4 { printf "line %d has %d fields, want 4: %s\n", NR, NF, $0 > "/dev/stderr"; bad = 1; next }
  $1 == "" || $2 == "" { printf "line %d has an empty machine or scenario\n", NR > "/dev/stderr"; bad = 1 }
  $3 !~ /^[0-9]+([.][0-9]+)?$/ { printf "line %d: score %s is not a plain number\n", NR, $3 > "/dev/stderr"; bad = 1 }
  $4 !~ /^[0-9]+([.][0-9]+)?$/ { printf "line %d: tolerance %s is not a plain number\n", NR, $4 > "/dev/stderr"; bad = 1 }
  $3 + 0 <= 0 { printf "line %d: score must be > 0\n", NR > "/dev/stderr"; bad = 1 }
  $4 + 0 > 50 { printf "line %d: tolerance %s%% is absurd (keep it <= 50)\n", NR, $4 > "/dev/stderr"; bad = 1 }
  END { exit bad ? 1 : 0 }
' "$FILE" || fail "malformed rows in $FILE"

# The five scenarios the binary knows about. A typo here would silently drop a
# scenario from every judgement, so the names are pinned.
for scenario in fmt_json fmt_json_utf8 real_json real_json_utf8 real_text_utf8; do
  grep -q "	$scenario	" "$FILE" || fail "no row for scenario '$scenario' in $FILE"
done

# One machine class must not appear twice for the same scenario.
dupes=$(awk -F'\t' '/^#/ || NF != 4 { next } { print $1 "/" $2 }' "$FILE" | sort | uniq -d)
[ -z "$dupes" ] || fail "duplicate machine/scenario rows: $dupes"

echo "budgets: $FILE ok ($(awk -F'\t' '/^#/ || NF == 0 { next } { n++ } END { print n + 0 }' "$FILE") rows)"
