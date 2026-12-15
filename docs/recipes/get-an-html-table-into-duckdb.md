# Get an HTML table from a page into DuckDB

Use this when the data you want is a `<table>` in an HTML page.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
cat > ports.html <<'EOF'
<html><body>
<h1>Ports</h1>
<table>
  <tr><th>service</th><th>port</th><th>note</th></tr>
  <tr><td>web</td><td>80</td><td><a href="/a">public</a></td></tr>
  <tr><td>db</td><td>5432</td><td></td></tr>
</table>
<table><tr><th>key</th></tr><tr><td>v</td></tr></table>
</body></html>
EOF
```

## Query

```postgresql
-- List the tables in the page
SELECT t.table_index, t.headers, t.num_rows
FROM (SELECT unnest(html_extract_tables_json(content)) AS t FROM read_text('ports.html'));

-- Load the first table with real types
CREATE TABLE ports AS
SELECT r[1] AS service, r[2]::INTEGER AS port, nullif(r[3], '') AS note
FROM (SELECT unnest(t.table_data) AS r
      FROM (SELECT unnest(html_extract_tables_json(content)) AS t FROM read_text('ports.html'))
      WHERE t.table_index = 0);

SELECT * FROM ports;
```

## Output

```text
┌─────────────┬───────────────────────┬──────────┐
│ table_index │        headers        │ num_rows │
├─────────────┼───────────────────────┼──────────┤
│ 0           │ [service, port, note] │ 2        │
│ 1           │ [key]                 │ 1        │
└─────────────┴───────────────────────┴──────────┘
┌─────────┬──────┬────────┐
│ service │ port │  note  │
├─────────┼──────┼────────┤
│ web     │ 80   │ public │
│ db      │ 5432 │ NULL   │
└─────────┴──────┴────────┘
```

## Notes and limits

- `table_data` holds the body rows as text. Cast each column yourself.
- A cell keeps only its text. The link target in `<a href>` is not in the result; use `html_extract_links` for links.
- An empty cell is an empty string, not `NULL`.
- `table_index` counts the tables in document order, from 0.

Combines with: `httpfs`, to read the page from a URL (not tested on this page).

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
