# Turn an XML or RSS feed into a typed table

Use this when a feed or an export has one repeated element for each record.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
cat > feed.xml <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0">
  <channel>
    <title>Release notes</title>
    <item><title>Version 1.2</title><link>https://example.com/1.2</link><pubDate>Mon, 02 Mar 2026 09:00:00 GMT</pubDate><category>fix</category><category>docs</category><id>00123</id></item>
    <item><title>Version 1.1</title><link>https://example.com/1.1</link><pubDate>Tue, 10 Feb 2026 09:00:00 GMT</pubDate><category>feature</category><id>00099</id></item>
    <item><title>Version 1.0</title><link>https://example.com/1.0</link><pubDate>Mon, 05 Jan 2026 09:00:00 GMT</pubDate><id>00001</id></item>
  </channel>
</rss>
EOF
```

## Query

```postgresql
CREATE TABLE releases AS
SELECT title, link, id, coalesce(category, []) AS category,
       strptime(pubDate, '%a, %d %b %Y %H:%M:%S GMT') AS published
FROM read_xml('feed.xml',
              record_element := 'item',
              force_list := ['category'],
              columns := {title: 'VARCHAR', link: 'VARCHAR', id: 'VARCHAR',
                          category: 'VARCHAR[]', pubDate: 'VARCHAR'});
SELECT title, id, category, published FROM releases ORDER BY published;
```

## Output

```text
┌─────────────┬───────┬─────────────┬─────────────────────┐
│    title    │  id   │  category   │      published      │
├─────────────┼───────┼─────────────┼─────────────────────┤
│ Version 1.0 │ 00001 │ []          │ 2026-01-05 09:00:00 │
│ Version 1.1 │ 00099 │ [feature]   │ 2026-02-10 09:00:00 │
│ Version 1.2 │ 00123 │ [fix, docs] │ 2026-03-02 09:00:00 │
└─────────────┴───────┴─────────────┴─────────────────────┘
```

## Notes and limits

- `record_element` names the element that becomes one row.
- `columns` fixes each type. An identifier such as `00099` then stays text.
- An RSS date (`Mon, 02 Mar 2026 ...`) is not a `DATE` by default. Parse it with `strptime`.
- Without `force_list`, an element that never repeats in the file becomes a single value, not a list.
- A `record_element` that matches nothing raises an error. Pass `allow_empty := true` to get zero rows.

Combines with: `httpfs`, to read a feed from a URL (not tested on this page).

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
