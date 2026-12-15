# Read XML files that are too large to load whole

Use this when a file is larger than `maximum_file_size` (16 MB by default), or when you read many files at once.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
mkdir -p logs
for day in 1 2; do
  {
    printf '<log>'
    for i in $(seq 1 3000); do
      level=info; [ $((i % 10)) -eq 0 ] && level=warn
      printf '<e><id>%s</id><level>%s</level></e>' "$i" "$level"
    done
    [ "$day" = 2 ] && printf '<e><id>3001</id><level>error</level><trace>disk full</trace></e>'
    printf '</log>'
  } > logs/day$day.xml
done
```

## Query

```postgresql
-- The limit is set low here so that each file is over it.
SELECT filename, level, count(*) AS events
FROM read_xml('logs/*.xml', record_element := 'e', filename := true,
              maximum_file_size := 50000)
GROUP BY ALL
ORDER BY ALL;

-- A sample can miss a field that appears late. Here the sample is 100 records. A streamed pass over every record finds it.
SELECT column_name, column_type
FROM (DESCRIBE SELECT * FROM read_xml('logs/day2.xml', record_element := 'e',
                                      maximum_file_size := 50000, sample_size := 100));

SELECT column_name, column_type
FROM (DESCRIBE SELECT * FROM read_xml('logs/day2.xml', record_element := 'e',
                                      maximum_file_size := 50000, inference_mode := 'sax'));
```

## Output

```text
┌───────────────┬───────┬────────┐
│   filename    │ level │ events │
├───────────────┼───────┼────────┤
│ logs/day1.xml │ info  │ 2700   │
│ logs/day1.xml │ warn  │ 300    │
│ logs/day2.xml │ error │ 1      │
│ logs/day2.xml │ info  │ 2700   │
│ logs/day2.xml │ warn  │ 300    │
└───────────────┴───────┴────────┘
┌─────────────┬─────────────┐
│ column_name │ column_type │
├─────────────┼─────────────┤
│ id          │ INTEGER     │
│ level       │ VARCHAR     │
└─────────────┴─────────────┘
┌─────────────┬─────────────┐
│ column_name │ column_type │
├─────────────┼─────────────┤
│ id          │ INTEGER     │
│ level       │ VARCHAR     │
│ trace       │ VARCHAR     │
└─────────────┴─────────────┘
```

## Notes and limits

- A file over `maximum_file_size` is read as a stream (`streaming := true` is the default).
- With `streaming := false`, a file over the limit raises `exceeds maximum size limit`. With `ignore_errors := true` as well, that file is skipped with no error.
- For a file over the limit, the schema comes from a sample of the records. A field first seen after the sample is left out, with no error.
- Use `inference_mode := 'sax'` to infer from every record, or name the fields in `columns`.
- `record_element` must be a tag name or a path of element names for a streamed read. Other XPath needs the file to fit in the limit.

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
