# Fix wrong column types from XML

Use this when `read_xml` infers a type that is not what you want, such as a date format or a missing-value marker.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
cat > orders.xml <<'EOF'
<orders>
  <order><code>007</code><shipped>03/04/2026</shipped><price>N/A</price><gift>yes</gift></order>
  <order><code>042</code><shipped>15/04/2026</shipped><price>19.50</price><gift>no</gift></order>
</orders>
EOF
```

## Query

```postgresql
-- Default inference
SELECT column_name, column_type
FROM (DESCRIBE SELECT * FROM read_xml('orders.xml', record_element := 'order'));

-- Say how the dates look and what means missing
SELECT * FROM read_xml('orders.xml', record_element := 'order',
                       datetime_format := '%d/%m/%Y', nullstr := 'N/A');

-- Or fix each type yourself
SELECT * FROM read_xml('orders.xml', record_element := 'order',
                       datetime_format := '%d/%m/%Y', nullstr := 'N/A',
                       columns := {code: 'VARCHAR', shipped: 'DATE',
                                   price: 'DECIMAL(8,2)', gift: 'VARCHAR'});

-- Or take everything as text
SELECT * FROM read_xml('orders.xml', record_element := 'order', all_varchar := true);
```

## Output

```text
┌─────────────┬─────────────┐
│ column_name │ column_type │
├─────────────┼─────────────┤
│ code        │ VARCHAR     │
│ shipped     │ DATE        │
│ price       │ VARCHAR     │
│ gift        │ BOOLEAN     │
└─────────────┴─────────────┘
┌──────┬────────────┬───────┬───────┐
│ code │  shipped   │ price │ gift  │
├──────┼────────────┼───────┼───────┤
│ 007  │ 2026-04-03 │ NULL  │ true  │
│ 042  │ 2026-04-15 │ 19.50 │ false │
└──────┴────────────┴───────┴───────┘
┌──────┬────────────┬───────┬──────┐
│ code │  shipped   │ price │ gift │
├──────┼────────────┼───────┼──────┤
│ 007  │ 2026-04-03 │ NULL  │ yes  │
│ 042  │ 2026-04-15 │ 19.50 │ no   │
└──────┴────────────┴───────┴──────┘
┌──────┬────────────┬───────┬──────┐
│ code │  shipped   │ price │ gift │
├──────┼────────────┼───────┼──────┤
│ 007  │ 03/04/2026 │ N/A   │ yes  │
│ 042  │ 15/04/2026 │ 19.50 │ no   │
└──────┴────────────┴───────┴──────┘
```

## Notes and limits

- `datetime_format` uses `strptime` codes. Without it, `03/04/2026` can be read as March 4 or April 3.
- `nullstr` is case-sensitive. A marked value becomes `NULL` and does not count against the inferred type.
- `columns` also limits the output to the fields you name.
- `all_varchar := true` keeps each value as written.

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
