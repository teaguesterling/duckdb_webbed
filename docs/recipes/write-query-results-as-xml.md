# Write query results as XML

Use this when another program needs your result as XML.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
cat > people.csv <<'EOF'
id,name,note
1,Ann,a<b
2,Bo,
EOF
```

## Query

```postgresql
-- One XML string for the whole result
CREATE TABLE people AS FROM 'people.csv';

COPY (SELECT to_xml(list(p), 'person') FROM people p)
TO 'people.xml' (FORMAT csv, HEADER false, QUOTE '', ESCAPE '');

SELECT content FROM read_text('people.xml');

-- Read it back to check it
SELECT * FROM read_xml('people.xml', record_element := 'person');

-- JSON converts too
SELECT json_to_xml('{"a":1,"b":"<x>"}') AS xml;
```

## Output

```text
┌────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────┐
│                                                                                        content                                                                                         │
├────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────┤
│ <?xml version="1.0" encoding="UTF-8"?>\n<person_list><person><id>1</id><name>Ann</name><note>a&lt;b</note></person><person><id>2</id><name>Bo</name><note/></person></person_list>\n\n │
└────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────┘
┌────┬──────┬──────┐
│ id │ name │ note │
├────┼──────┼──────┤
│ 1  │ Ann  │ a<b  │
│ 2  │ Bo   │ NULL │
└────┴──────┴──────┘
┌───────────────────────────────────────────────────────────────────────────────┐
│                                      xml                                      │
├───────────────────────────────────────────────────────────────────────────────┤
│ <?xml version="1.0" encoding="UTF-8"?>\n<root><a>1</a><b>&lt;x&gt;</b></root> │
└───────────────────────────────────────────────────────────────────────────────┘
```

## Notes and limits

- The root element is the node name plus `_list`, here `person_list`.
- Special characters are escaped: `a<b` is written as `a&lt;b`.
- A `NULL` value is written as an empty element.
- There is no `COPY ... (FORMAT xml)`. The `FORMAT csv` options with no quote and no escape write the string as it is.

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
