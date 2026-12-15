# Select records in XML that uses namespaces

Use this when the elements have a prefix such as `cat:book`, or the file declares a default namespace.

## Install

```postgresql
INSTALL webbed FROM community;
LOAD webbed;
```

## Make the input

```bash
cat > catalog.xml <<'EOF'
<?xml version="1.0"?>
<cat:catalog xmlns:cat="urn:example:catalog" xmlns="urn:example:meta">
  <cat:book isbn="1"><title>Dune</title><cat:price cur="EUR">9.50</cat:price></cat:book>
  <cat:book isbn="2"><title>Emma</title><cat:price cur="USD">7.00</cat:price></cat:book>
</cat:catalog>
EOF
```

## Query

```postgresql
-- Which namespaces does the file declare?
SELECT xml_namespaces(content) AS namespaces FROM read_text('catalog.xml');

-- One row for each book. `book` is the local name.
SELECT * FROM read_xml('catalog.xml', record_element := 'book');

-- XPath with your own prefixes. A default namespace needs a prefix too.
SELECT xml_extract_text(content, '//m:title', map {'m': 'urn:example:meta'}) AS titles,
       xml_extract_text(content, '//c:price', map {'c': 'urn:example:catalog'}) AS prices
FROM read_text('catalog.xml');
```

## Output

```text
┌────────────────────────────────────────────────────┐
│                     namespaces                     │
├────────────────────────────────────────────────────┤
│ {cat='urn:example:catalog', ''='urn:example:meta'} │
└────────────────────────────────────────────────────┘
┌──────┬───────┬─────────────────────────────┐
│ isbn │ title │            price            │
├──────┼───────┼─────────────────────────────┤
│ 1    │ Dune  │ {'#text': 9.50, 'cur': EUR} │
│ 2    │ Emma  │ {'#text': 7.00, 'cur': USD} │
└──────┴───────┴─────────────────────────────┘
┌──────────────┬──────────────┐
│    titles    │    prices    │
├──────────────┼──────────────┤
│ [Dune, Emma] │ [9.50, 7.00] │
└──────────────┴──────────────┘
```

## Notes and limits

- `record_element` matches the local name. `prefix:name` also matches the prefix, so `book` and `cat:book` both work when the prefix is in the file.
- In XPath, the prefix you choose does not need to match the file. The namespace address must match.
- An element with attributes becomes a struct. Its text is in `#text` and each attribute has its own field.
- `//*[local-name()='title']` selects by local name and ignores namespaces.

Tested on DuckDB 2.0.1, webbed 2.18.0 (community builds).
