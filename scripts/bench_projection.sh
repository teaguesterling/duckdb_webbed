#!/bin/bash
# Timing probe for issue 291: projection pushdown in the read_xml scan.
#
# Usage: scripts/bench_projection.sh <duckdb-binary> <work-dir> [runs]
#
# <duckdb-binary> is build/release/duckdb; the extension loads from beside it.
#
# Generates a wide XML file in <work-dir> (50 VARCHAR children per record,
# 200,000 records) if it is not there yet, then times each query <runs> times
# (default 3) with the CLI's .timer. Output rows are discarded (.mode trash), so
# the time is the scan, not printing. Run base and head on the same node.
#
# Queries: SELECT one column against SELECT *, for an inferred schema (DOM),
# an explicit 50-column schema (DOM), and the SAX path (maximum_file_size below
# the file size).
set -euo pipefail

DUCKDB=${1:?duckdb binary}
WORK=${2:?work dir}
RUNS=${3:-3}
EXT="$(dirname "$DUCKDB")/extension/webbed/webbed.duckdb_extension"
COLS=50
RECORDS=200000
FILE="$WORK/wide_${COLS}x${RECORDS}.xml"

mkdir -p "$WORK"
if [ ! -s "$FILE" ]; then
	"$DUCKDB" -no-agent -c "
		COPY (
			SELECT '<root>' AS x
			UNION ALL
			(SELECT '<r>' || string_agg('<c' || c || '>v' || r || '_' || c || '</c' || c || '>', '' ORDER BY c) || '</r>'
			 FROM range($RECORDS) t(r), range($COLS) u(c) GROUP BY r ORDER BY r)
			UNION ALL
			SELECT '</root>'
		) TO '$FILE' (HEADER false, QUOTE '', FORMAT csv);"
fi

ALL_COLS=$(seq -s, 0 $((COLS - 1)) | sed -E "s/([0-9]+)/'c\1': 'VARCHAR'/g")
SRC_INFER="read_xml('$FILE', record_element := 'r', maximum_file_size := 4294967295)"
SRC_EXPLICIT="read_xml('$FILE', record_element := 'r', maximum_file_size := 4294967295, columns := {$ALL_COLS})"
SRC_SAX="read_xml('$FILE', record_element := 'r', maximum_file_size := 1048576, columns := {$ALL_COLS})"

run() {
	local label=$1 sql=$2
	for i in $(seq 1 "$RUNS"); do
		local t
		t=$(printf "LOAD '%s';\n.mode trash\n.timer on\n%s;\n" "$EXT" "$sql" | "$DUCKDB" -unsigned -no-agent 2>&1 |
			sed -nE 's/^Run Time \(s\): real ([0-9.]+).*/\1/p' | tail -1)
		echo "$label	run$i	$t"
	done
}

echo "file	$(stat -c %s "$FILE") bytes"
run "infer_one" "SELECT c7 FROM $SRC_INFER"
run "infer_all" "SELECT * FROM $SRC_INFER"
run "explicit_one" "SELECT c7 FROM $SRC_EXPLICIT"
run "explicit_all" "SELECT * FROM $SRC_EXPLICIT"
run "sax_one" "SELECT c7 FROM $SRC_SAX"
run "sax_all" "SELECT * FROM $SRC_SAX"
run "explicit_count" "SELECT count(*) FROM $SRC_EXPLICIT"
