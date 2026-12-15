# Extract every matching element from an XML column

Use this when a table or Parquet file holds XML text in a column.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
duckdb -c "COPY (SELECT * FROM (VALUES
  (1, '<feed><link rel=\"self\" href=\"/a\"/><tag>x &amp; y</tag><tag>z</tag></feed>'),
  (2, '<feed/>')) AS v(id, body)) TO 'docs.parquet'"
```

## Query

```postgresql
-- One row for each match. Entities are decoded.
SELECT id, unnest(xml_extract_text(body, '//tag')) AS tag
FROM 'docs.parquet';

-- Keep one row for each document
SELECT id,
       xml_extract_text(body, '//tag') AS tags,
       xml_extract_elements(body, '//link') AS links,
       xml_extract_text(body, '//link/@href') AS hrefs
FROM 'docs.parquet';
```

## Output

```text
┌────┬───────┐
│ id │  tag  │
├────┼───────┤
│ 1  │ x & y │
│ 1  │ z     │
└────┴───────┘
┌────┬────────────┬──────────────────────────────────┬───────┐
│ id │    tags    │              links               │ hrefs │
├────┼────────────┼──────────────────────────────────┼───────┤
│ 1  │ [x & y, z] │ ['<link rel="self" href="/a"/>'] │ [/a]  │
│ 2  │ []         │ []                               │ []    │
└────┴────────────┴──────────────────────────────────┴───────┘
```

## Notes and limits

- `xml_extract_text` returns text. `xml_extract_elements` returns the markup of each match.
- A document with no match gives an empty list.
- A `NULL` value gives `NULL`. A value that is not XML gives an empty list, with no error. Check such rows with `xml_valid`.

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
