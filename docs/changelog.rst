Changelog
=========

v2.19.0 (Current)
-----------------

Output change in ``read_html_blocks`` (#335, #341). A path in a list that matches no file now
raises, also with ``ignore_errors := true``, as in ``read_xml``. The v2.18.0 entry on this page
says ``ignore_errors`` skips it. That was true only for ``read_html_blocks``. ``read_xml``,
``read_html`` and their ``_objects`` variants already raised on a missing path in v2.18.0, with
``ignore_errors`` or without it. To skip a missing path, pass ``allow_empty := true``. With
``allow_empty := true``, a read where no path matches returns no rows.
``ignore_errors`` still skips a file that fails as a document.

Other changes
~~~~~~~~~~~~~

- ``read_html_blocks`` takes ``allow_empty`` (#341).
- New usage recipes in the docs, and an ``llms.txt`` for the docs site (#340).
- The v2.18.0 entry on this page now states the streamed ``read_xml`` limits and the
  ``allow_empty`` row behaviour as measured (#339).

v2.18.0
-------

v2.17.1 was not released. Its changes are in this release, under *Other changes*.

Changes contributed by **@bendrucker** (#331, #337).

Output changes
~~~~~~~~~~~~~~

This release has four design changes: #327, #331, #316 and #337. The release policy allows two.
#316 keeps a run of text whole across ``<script>`` and ``<style>``, as a browser shows it. No
reference covers that, and Pandoc splits the run there. #337 streams large XML files in
``read_xml`` for the speed and memory gains in #285, and ``inference_mode := 'dom'`` gets the old
output back. The maintainer chose to ship both in this release.

Design: ``root_element`` in ``read_xml`` and ``read_html`` (#327, fixes #323). It now means the
same in DOM and streaming reads: the first element, in document order, whose local name equals
the value (``prefix:name`` also matches the prefix), and its child elements are the rows. There is
no way to get the old output back.

- A document with a default namespace now returns the named element's children in DOM reads. DOM
  used to find no match and read the children of the document root.
- A name that matches no element raises ``root_element 'X' matched no element in "<file>".`` It
  used to read the root's children (DOM) or return no rows (streaming). With ``ignore_errors := true``
  the file is skipped.

Design: ``allow_empty`` in ``read_xml`` and ``read_html`` (#331, fixes #330).

- With ``allow_empty := true``, a ``record_element`` that matches no element in any file read for
  schema inference no longer raises. The read binds one ``xml XML`` column (``html HTML`` in
  ``read_html``), plus the ``filename`` column when it's set. It returns no rows, unless a file
  past the schema sample has records: those come back whole in that column. When some sampled
  files match, inference runs on them as before. To get the error back, leave ``allow_empty`` unset.
  The error (#290) now names ``allow_empty := true`` next to ``columns``. A malformed file still
  raises with or without the flag.

Correction: with ``record_element`` and ``ignore_errors := true``, when every file read for schema
inference fails to parse, the records of a later file now come back whole in the ``xml`` column
(#331). Each used to be NULL. This needs no ``allow_empty``.

Design: spacing in ``plain`` blocks in the HTML block reader (#316, fixes #314). There is no way
to get the old output back.

- A ``plain`` block no longer starts or ends with a space next to a block boundary: ``'outer '``
  is now ``'outer'``. This matches the ``nested_list`` case of the duck_blocks conformance corpus.
- A comment no longer splits a run of text into several ``plain`` blocks. This matches Pandoc and
  the ``nested_list_comment`` case of the corpus.
- A ``<script>``, ``<style>``, ``<noscript>``, ``<template>`` or ``<svg>`` no longer splits a run
  of text either. No reference covers this part, and Pandoc splits the run at ``<script>`` and
  ``<style>``, so the change is ``design``.
- ``duck_blocks_to_html`` now writes a newline between two ``plain`` blocks with no tag between
  them, unless the first already ends in whitespace. It used to write nothing between them.

Design: streamed reads of large XML files in ``read_xml`` (#337, #285). Under the default
``inference_mode := 'auto'``, a file over 16 MiB that can seek, and that fits a raised
``maximum_file_size``, now streams: bind infers it in one streamed pass, as
``inference_mode := 'sax'`` does, and the scan returns rows as records complete. Valid input
returns the same columns, types and rows. To get the old output back, pass
``inference_mode := 'dom'``.

- With a ``LIMIT``, a malformed file whose error comes after its first parse chunk can return rows
  where it raised.
- A document nested 257 to 2048 elements deep now reads where it raised. A deeper document still
  raises.
- The streamed read lifts more libxml2 limits. These now read where they raised: text, an
  attribute value, a CDATA section, a comment or a processing instruction over 10,000,000 bytes;
  a name over 50,000 bytes; and a deeper chain of entity references (30 reads, 100 still raises).
  ``ignore_errors := true`` no longer skips such a file. To get the errors back, pass
  ``inference_mode := 'dom'``.
- A record that spans more than a quarter of ``memory_limit`` now raises the streamed record-size
  error, where the DOM read it.

Correction: under ``namespaces := 'keep'``, a streamed read matches a bare ``record_element``
against a prefixed element by local name, as the ``record_element`` parameter documents and the
DOM read does (#337). ``record_element := 'item'`` now reads ``<p:item>`` records under
``inference_mode := 'sax'`` and in a file over ``maximum_file_size``. It used to raise or return no
rows.

Parity: a ``paragraph`` that a block follows no longer ends with a space (#325, fixes #319):
``<p>para <ul>...`` gives ``para``. This matches Pandoc and the ``paragraph_before_list`` case of
the duck_blocks conformance corpus.

Fixes
~~~~~

Error and memory-limit changes. No query results change.

- A parse error from ``read_xml`` or ``read_xml_objects`` adds ``The file has N bytes.``, so a
  file that was cut short shows its size (#329). Under ``errors_as_json`` the key is
  ``input_size``. A streamed read of input that cannot seek gives no size.
- A ``read_html`` error names the file (#333).
- ``read_html_blocks`` estimates the memory a file needs with new weights, so a given
  ``memory_limit`` accepts some files it refused and refuses others it read (#320).
- ``read_html_blocks`` no longer underestimates UTF-16, ISO-2022 or invalid UTF-8 input, so it
  can refuse such a file at a ``memory_limit`` where it used to read it (#326, #332).

Performance. No query results change.

- Parsing a large file from S3 or HTTP makes far fewer requests: a 20 MB file went from 10,003
  to 41 in a test (#321, #285).
- A streamed read makes fewer requests too: a 20 MB file went from 331 to 8 in a test. Each
  open stream holds up to 8 MiB more memory (#322).
- A large file that streams under the design change above no longer builds the whole document,
  and a ``LIMIT`` stops the read early (#337). In a test, ``LIMIT 10`` over a 69 MB file over HTTP
  took 0.7s instead of 1.8s, and peak memory fell from about 1.0 GB to 78 MB.
- A streamed inference pass over the whole file reads the next part of the file while it parses the
  current one (#337).

Other changes
~~~~~~~~~~~~~

- The ``duck_blocks`` vocabulary follows spec 1.6 (#312). The change is additive.
- webbed builds against DuckDB main (#311, #313).
- The conformance tests use ``duck_block_utils`` v4.3.0 (#315).
- Tests pin the error for a file cut inside a start tag (#317).

v2.17.0
-------

webbed v2.17.0 needs DuckDB v2.0 or later (#292). DuckDB v1.x is no longer supported.

Changes contributed by **@bendrucker** (#287, #293, #306).

Output change in ``read_xml_objects`` and ``read_html_objects`` (#292). The two readers read
files through DuckDB's multi-file reader, as ``read_json_objects`` does.

- ``filename := true`` puts the ``filename`` column after ``xml`` (``html`` in
  ``read_html_objects``). It used to be the first column. To get the old order, select the
  columns by name: ``SELECT filename, xml FROM read_xml_objects(...)``.
- A path with ``key=value`` directories, such as ``year=2024/a.xml``, adds one column for each
  key (hive partitioning), as in ``read_json_objects``. To read without these columns, pass
  ``hive_partitioning := false``.
- A pattern in a list that matches no file is an error, also with ``ignore_errors := true``. It
  used to be skipped. To skip it, pass ``allow_empty := true``. ``ignore_errors`` still skips a
  file that does not parse or is over ``maximum_file_size``.

New parameters in ``read_xml_objects`` and ``read_html_objects``.

- ``filename`` also takes a string, which names the column: ``filename := 'src'``. A string is
  always a name, so ``filename := 'true'`` adds a column called ``true``. It used to add
  ``filename``. Pass ``filename := true``, without quotes, for the old column. A query can select
  the ``filename`` column without the parameter.
- ``hive_partitioning``, ``hive_types``, ``hive_types_autocast``, ``union_by_name`` and
  ``allow_empty`` work as in ``read_json_objects``.

Error changes in ``read_xml_objects`` and ``read_html_objects``. No query results change.

- A pattern that matches no file raises the IO error ``No files found that match the pattern``,
  also with ``ignore_errors := true``. With ``ignore_errors`` it used to raise an Invalid Input
  error.
- A NULL pattern, a NULL ``filename`` or an empty list of patterns raises DuckDB's message for
  it, as ``read_json_objects`` does.

Output change in ``read_xml`` and ``read_html`` (#292). The two readers read files through
DuckDB's multi-file reader, as ``read_json`` does.

- ``filename := true`` puts the ``filename`` column after the data columns. It used to be the
  first column. To get the old order, select the columns by name:
  ``SELECT filename, * EXCLUDE (filename) FROM read_xml(...)``.
- A path with ``key=value`` directories, such as ``year=2024/a.xml``, adds one column for each
  key (hive partitioning), as in ``read_json``. To read without these columns, pass
  ``hive_partitioning := false``.
- A pattern in a list that matches no file is an error, also with ``ignore_errors := true``. It
  used to be skipped. To skip it, pass ``allow_empty := true``. ``ignore_errors`` still skips a
  file that does not parse or is over ``maximum_file_size``.
- ``sample_files := 0`` and values below ``-1`` are an error, as in ``read_json``'s
  ``maximum_sample_files``. ``0`` used to read one file, and other negative values every file.
  Pass ``sample_files := 1`` or ``sample_files := -1``.

New parameters in ``read_xml`` and ``read_html``.

- ``filename`` also takes a string, which names the column: ``filename := 'src'``. A query can
  select the ``filename`` column without the parameter.
- ``hive_partitioning``, ``hive_types``, ``hive_types_autocast`` and ``allow_empty`` work as in
  ``read_json``.
- ``schema``, ``file_row_number`` and ``column_statistics`` come from DuckDB's multi-file reader
  and work as in ``read_json``. ``file_row_number := true`` raises ``The file_row_number option
  is not supported by this reader``, as in ``read_json``.
- The path argument also takes a ``VARIANT`` that holds a path, as in ``read_json``.

Error changes in ``read_xml`` and ``read_html``. No query results change.

- A pattern that matches no file raises the IO error ``No files found that match the pattern``,
  also with ``ignore_errors := true``. With ``ignore_errors`` it used to raise an Invalid Input
  error.
- ``sample_files := NULL`` raises ``Cannot use NULL as argument to key "sample_files"``. It
  used to raise an internal error.
- The ``record_element`` no-match error no longer says how many files schema inference read.
- A NULL pattern, a NULL ``filename`` or an empty list of patterns raises DuckDB's message for
  it, as ``read_json`` does.

Output change in ``read_xml``, ``read_html``, ``parse_xml`` and ``parse_html``.

- A file with no element matching ``record_element`` contributes no columns to a
  ``union_by_name`` read. It used to add an all-NULL ``content VARCHAR`` column, which also
  widened a real ``content`` child to VARCHAR. A call where nothing matches raises, as the entry
  below says.
- A ``record_element`` path of element names (``root/item``, ``/root/item``, ``//parent/item``)
  matches each step by local name, as a tag name and a ``force_list`` path do (#290). Under a
  default namespace (``<catalog xmlns="...">``) every such path returned no rows, and only
  ``local-name()`` at each step matched. A relative path such as ``root/item`` starts at the
  document, as in XPath, and selects what ``/root/item`` does. It returned no rows.
- A ``record_element`` path of element names selects only the outermost matching elements, as a
  tag name does. ``//a/b`` over ``<a><b><a><b/></a></b></a>`` returns one row, and the inner
  ``b`` stays in its ``a`` column, as in a streamed read. XPath returned the nested ``b`` as a
  second row.
- A streamed read skips records beneath an element with ``xsi:nil="true"``, as the DOM reader
  does. It used to return them. A file over ``maximum_file_size`` and ``streaming := true``
  therefore return the same rows as a DOM read.
- ``read_xml``, ``read_html``, ``parse_xml`` and ``parse_html`` raise an error when
  ``record_element`` matches no element in any file read for schema inference, or in the parsed
  document (#290, #296). The error names the root element, and for an XPath expression
  under a default namespace it explains that an unprefixed name doesn't match there. Such a read
  used to bind one ``content VARCHAR`` column with no rows, so a misspelled name or a namespace
  mismatch read as a file without records. For a file that may have no records, such as an empty
  feed, pass ``columns``, which skips inference and reads the file as no rows. ``read_xml`` and
  ``read_html`` also take ``inference_mode := 'none'``, which reads no file at bind and returns no
  rows. When inference read only some of the files, pass ``sample_files := -1`` or
  ``union_by_name := true`` to read every file; the error does not name these parameters.
  ``ignore_errors := true`` still returns the opaque ``xml`` or ``html`` column with no rows.

Fixes

- A file over ``maximum_file_size`` streams a ``record_element`` path of element names through
  SAX. It used to raise the size error, since only a tag name streamed (#290).

Error changes in the readers. No query results change.

- A parse error names the line, the column and the element path where the XML fails, and for a
  streamed read the record (#289). libxml2's report of the source line follows. Under
  ``errors_as_json`` the same fields are JSON keys. The error used to say only ``SAX parsing
  error`` or ``contains invalid XML``.
- The size error tells how to raise the limit: ``File ... exceeds maximum size limit (N bytes);
  raise it with the maximum_file_size parameter`` (#286). This also applies to
  ``read_html_blocks``.
- A streamed read's parse error is an Invalid Input error. It used to be an IO error.
- A parse error's element path cuts each element name to 256 bytes and marks the cut with ``...``
  (#295). A streamed read accepts very long names, and one 5,000,000-byte name made a 5 MB
  error message.
- A test pins issue #285: a file over ``maximum_file_size`` streams in ``read_xml`` and returns
  the rows of a DOM read, and ``read_xml_objects`` raises the size error that names
  ``maximum_file_size``. The reported 69 MB ``compo.xml`` reads the same from local disk and over
  HTTP with range reads. The bare "SAX parsing error" text is gone since #289.

New parameter. The default output does not change.

- ``read_xml`` and ``read_html`` take ``inference_mode := 'auto' | 'dom' | 'sax' | 'none'`` (#291).
  ``'auto'``, the default, keeps today's choice. ``'sax'`` streams every record and infers the same
  columns and types as ``'dom'`` without holding the document. On a 200 MB file of 50 columns and
  200,000 records, schema inference at bind used about 0.1 GB against 3.0 GB. The scan streams
  too (#301), so a full read peaked at 0.1 GB against 3.0 to 5.8 GB under ``'dom'``. ``'none'`` reads no file at bind:
  one column, ``xml`` (``html`` in ``read_html``), holds each record element whole, for the XPath
  functions. ``auto_detect`` is
  documented as what it is: accepted, with no effect. The function reference and the README
  said it enabled schema detection; they now say it is ignored and point to ``inference_mode``. A
  test pins that ``auto_detect := false`` returns the same columns and rows as no option.

Performance in the readers. A query that returned rows returns the same rows.

- ``read_xml`` and ``read_html`` extract only the columns a query reads (#291). DuckDB used to
  discard the other columns after the scan had extracted and converted them. ``count(*)``
  extracts no column. So a value that does not match its column's type raises an error only in
  a query that reads that column; ``count(*)`` used to raise it too. This is a ``design`` output
  change: to get the error back, read the column. The DOM or SAX parse and bind-time schema inference still read the whole
  document. On a 50-column file of 200,000 records, a one-column read took 8.1 s against 12.1 s
  before (DOM, explicit ``columns``) and 6.1 s against 10.1 s (SAX), median of 3 runs.
- DOM schema inference finds columns and their shape with one pass over the records (#291). It
  used to build a string key and a hash map for every child of every record, then visit every
  instance of every column again. On the same file, binding an inferred read took 10.0 s against
  15.0 s, and a one-column read 21.4 s against 26.6 s, median of 3 runs.

v2.16.0
-------

Output changes in ``read_html_blocks``, ``parse_html_blocks`` and ``html_to_duck_blocks``.

- Text collapses each whitespace run to one space, as a browser renders it. Source indentation
  such as ``"\n      "`` used to pass through, and a markdown writer then read it as a code
  block. ``<pre>`` and ``<textarea>`` keep their whitespace.
- A table cell is one line of text. ``<br>`` and a block child, such as a list, become one space,
  and the cell edges are trimmed. ``x<br>y`` used to read as ``xy``, and source newlines and
  indentation stayed in the cell.
- ``<meta name>`` values for the browser or a crawler are no longer document metadata:
  ``viewport``, ``theme-color``, ``color-scheme``, ``format-detection``, ``referrer``,
  ``robots`` and ``generator``. A markdown writer used to put them in the front matter.
- A heading with no ``id`` gets a slug id of its text, by pandoc's ``auto_identifiers`` rule, as
  every duck_blocks reader does: ``<h2>Field guide</h2>`` gives ``attributes['id'] = 'field-guide'``,
  and ``<h2>Café</h2>`` gives ``café`` (#275, duckdb_markdown#111). ``id`` was absent.
  ``duck_blocks_to_html`` therefore writes ``<h2 id="field-guide">`` after a round trip.
- ``capture_attributes := 'classes'`` also copies ``role`` and ``lang`` (#275). A source ``role``
  was dropped on every element, even under ``'*'``. It now passes on every element except those
  whose block the vocabulary gives a role (``section``, ``list_item``, ``caption``). The default
  capture is unchanged.
- Table blocks keep their columns aligned when a cell spans (#274). ``<td colspan="2">x</td><td>y</td>``
  under three headers gave ``["x","y"]``, so ``y`` sat under the second header. It now gives
  ``["x","","y"]``. ``rowspan`` fills the rows below the same way.
- Table blocks carry the ``<caption>`` text in ``attributes['caption']`` (#274). It was dropped.
  A table nested in the caption is left out of that text.
- Spans read as HTML reads them: ``rowspan="0"`` spans the rest of its row group, and a leading
  ``+`` is allowed (``colspan="+2"``). Spans are bounded per table, so a small page cannot
  expand into a huge one.

Output change in ``duck_blocks_to_html``.

- A footnote body prints once, inside its ``note`` span (#272). A ``div`` block with
  ``attributes['source_type'] = 'footnote'`` whose ``id`` matches an inline ``note`` is skipped,
  with its children. That div used to print the body a second time. Citation bodies, and footnote
  bodies that no note references, still print. This is the shape panduck emits for RST footnotes.

- CI: webbed builds and passes its tests against DuckDB main again (#278, #279). An unregistered
  internal function that no longer compiled there is removed.

v2.15.1
-------

No query results change. One internal C++ class is renamed, so webbed and markdown link into one
static binary.

- webbed and markdown both defined ``duckdb::DuckBlockFunctions::Register``, so a build that linked
  both statically, such as a mobile app, failed with a duplicate symbol. webbed now names the class
  ``WebbedDuckBlockFunctions`` (#270). markdown v1.9.9 makes the matching change.
- CI: the WASM load test finds the duckdb-wasm bundle by the files the engine ships (#268). The
  live WASM load test is now a gate, pinned by a lockfile (#269).

v2.15.0
-------

Inference changes contributed by **@bendrucker** (#221, #222).

- Inference types a value as numeric only when the type gives back its exact text. ``007``,
  ``1.10`` and ``1e3`` stay VARCHAR. Under ``union_by_name``, an integer file beside a decimal
  file is DOUBLE only when every sampled integer is exact in a DOUBLE (#221).
- ``auto_type_candidates`` restricts the scalar types inference may choose, as in ``read_csv``.
  VARCHAR is always a candidate. Naming a type that inference never produces, such as DECIMAL,
  is an error. Under ``['TIMESTAMPTZ']``, a date or zoneless timestamp is TIMESTAMPTZ, read in
  the session time zone, as in ``read_csv`` (#242). The option with ``columns`` or ``all_varchar``
  is an error. See
  :ref:`auto-type-candidates` (#222).

Fixes from the duck_block review in #217.

- HTML deeper than libxml2's 256-level limit raises an error. It used to return a truncated
  block list.
- ``read_html_blocks`` decodes files by their byte order mark, ``<meta>`` charset or bytes, so
  a Latin-1 or windows-1252 page no longer reads as U+FFFD. ASCII and Latin-1 labels decode as
  windows-1252, and only labels from the WHATWG Encoding Standard count, as in browsers. A byte
  that isn't UTF-8 in a UTF-8 file reads as U+FFFD. A byte another declared charset doesn't
  define raises an error, and ``ignore_errors`` skips the file. It used to end the document
  there.
- ``read_html_blocks`` streams each file into its parse and buffers rows in buffer-managed
  memory. Each parse estimates its document's memory from the markup as it reads and reserves
  it from ``memory_limit``, shared by the threads. A file that doesn't fit beside the others is
  read again alone, and one that doesn't fit alone raises an Out of Memory error.
  ``ignore_errors`` skips such a file instead.
- A text node, attribute value, comment or tag past libxml2's 10,000,000-byte limit raises an
  error that names the limit. It used to read as empty.
- ``read_html_blocks`` reads a named pipe. It used to return no rows.
- The HTML walk is linear in document size. Inline ``<div>`` elements with attributes keep
  them as ``span`` inlines.
- ``duck_blocks_to_html`` nests containers up to level 254 and raises an error past it. It used
  to flatten everything below 64 levels. A ``<pre>`` without a ``<code>`` child, as it writes
  code past that level, takes its language from its own class.
- A table without ``<thead>`` takes headers only from a first row of ``<th>`` cells. A first row
  of ``<td>`` cells stays in ``rows``.
- ``read_xml``, ``read_html``, their ``_objects`` variants and ``read_html_blocks`` raise an
  error naming a pattern or path that matches no file, even inside a list. ``ignore_errors``
  skips it. A negative ``maximum_file_size`` raises an error.
- ``ignore_errors`` on ``read_html_blocks`` skips document errors and a file too large for
  ``memory_limit`` alone, and ``parse_html_blocks`` now honors it.
- A NULL boolean parameter, such as ``ignore_errors := NULL``, raises a binder error, as in
  ``read_csv``. It used to raise an INTERNAL error (#244).
- ``read_xml_objects`` and ``read_html_objects`` raise an error that names a file that isn't
  UTF-8, and point to ``read_xml``, ``read_html`` or ``read_blob``. They return each file as text,
  so a Latin-1 file can't be a value. The error used to be DuckDB's "Invalid unicode" (#244).
- A ``<meta>`` charset that starts in a file's first 1024 bytes is read to its end, so a label
  that crosses byte 1024 is read whole. ``iso-8859-15`` there used to read as ``iso-8859-1``
  (#244).

Fixes from the pre-release scan.

- ``json_to_xml`` and the ``JSON`` to ``XML`` cast raise an error for JSON nested deeper than
  256 levels. It used to crash DuckDB (#228).
- ``json_to_xml`` raises an error for a key that is not an XML name, such as ``"first name"``.
  It used to write the key as markup, so a crafted key could add elements (#228).
- ``to_xml(value, name)`` uses each row's name when ``name`` is a column. It used to write
  ``<xml>`` for every row (#229).
- ``read_xml``: an attribute and a child element with the same name are two columns. The
  attribute column takes ``attr_prefix``, such as ``@id`` beside ``id``. The same holds for
  fields inside a STRUCT. The attribute used to fill both (#230, #235).
- ``read_xml``: a tag-name ``record_element`` matches only the outermost elements. A nested
  match stays in its parent's column, as streaming always read it. Use an XPath expression to
  select nested elements as rows (#235).
- ``read_xml``: a record no longer fills a column with its own name beside other columns,
  inferred or declared. A record without that child reads NULL. A one-column schema named
  after the record still reads the record (#235).
- ``read_xml``: a ``TIMESTAMPTZ`` column with no recorded format, declared or nested, applies a
  numeric UTC offset. ``10:00:00+05`` used to read as 10:00 UTC.
- ``read_xml``: dates beside timestamps in one file stay VARCHAR while ``DATE`` is a candidate,
  and read as TIMESTAMP when ``auto_type_candidates`` excludes it. Timestamps in two formats
  read as TIMESTAMP. This matches ``read_csv``.
- ``html_unescape`` decodes entities and leaves all other text, tags included. It used to drop
  tags, and the text after ``</body>`` (#231).
- ``read_xml`` and ``parse_xml``: a column whose name differs from another only in case, such as
  ``<name>`` beside ``<Name>``, is renamed ``name_1``, as ``read_csv`` does. The read used to fail
  with a duplicate-column error (#248).
- ``read_xml``: struct fields whose names differ only in case, such as ``<a>`` beside ``<A>``,
  are one field, as ``union_by_name`` already merged them. The first-seen spelling names it. The
  read used to fail (#257).
- ``numeric_inference := 'lenient'`` types numbers by DuckDB's cast, as in v2.14.1 and earlier,
  so ``1.10`` is DOUBLE ``1.1``. The default, ``'exact'``, keeps the rule from #221 (#224).
- With ``sample_size := -1``, the out-of-sample error no longer advises ``sample_size := -1``.
- ``html_extract_tables`` returns ``<tfoot>`` rows after the body rows (#232).
- An XPath expression that holds a NUL byte raises an error. It used to end at the NUL, so the
  rest of the expression was ignored (#249).
- Under ``ignore_errors``, a value that doesn't cast to a declared DECIMAL, UUID or other type
  with no reader of its own reads as NULL. It used to fail the read with a chunk-count error
  (#246).
- ``namespaces := 'auto'`` ignores ``xmlns:p=`` in text or an attribute value. It used to treat
  that text as a declaration, skip the injection and return ``[]`` (#243).
- XPath can use a namespace prefix declared on an inner element. Only prefixes declared at the
  root used to be registered.
- ``namespaces := 'auto'`` works after more than one processing instruction, with a ``>`` in a
  root attribute value or a DOCTYPE, and with whitespace around ``=`` in a declaration. A
  comment or processing instruction inside the DOCTYPE may hold ``]``. It used to return ``[]``
  (#233).
- With ``sample_size := -1``, streaming widens a STRUCT or LIST leaf whose value past the first
  50 records doesn't fit, as DOM types it. It used to fail the read (#224).
- ``to_xml`` and ``json_to_xml`` write a NUL byte as U+FFFD and keep the text after it. They
  used to end the text at the NUL (#234).
- ``read_xml``: a date that fits two candidate formats, such as ``05/06/2024`` in a union of
  files with different day/month orders, raises an error that names both formats and
  ``datetime_format``. It used to name the ISO format (#247).
- ``read_xml``: a ``TIMESTAMPTZ`` or ``TIMETZ`` value reads the instant that ``::TIMESTAMPTZ`` and
  ``::TIMETZ`` read, as in ``read_csv``. With ICU loaded, a zone name such as ``America/New_York``
  or ``EST`` resolves. It used to raise. **Text with no offset reads in the session** ``TimeZone``.
  It used to read as UTC, so results change where ``TimeZone`` is not UTC. A ``%Z`` name in
  ``datetime_format`` is kept. It used to be dropped. Without ICU, zoneless text reads as UTC and
  a zone name raises, as before (#242).
- ``read_xml``: inference types zoned timestamp text as ``read_csv`` does. A column of zoneless
  text beside text with an offset, a zone name or ``Z`` is TIMESTAMPTZ. So is a union of a
  zoneless file with a zoned one. These used to be VARCHAR. Text with a ``UTC`` suffix is
  TIMESTAMP. TIME beside TIMETZ stays VARCHAR (#242).

v2.14.1
-------

**Security: a long class on** ``<pre><code>`` **crashed DuckDB.** ``html_to_duck_blocks``,
``read_html_blocks`` and ``parse_html_blocks`` matched the ``language-`` class with
``std::regex``, which recurses per character. A class of about 64 KB in untrusted HTML overflowed
the stack and took the process down with SIGSEGV. A linear scan now reads the class, with the
same results. Claude (Opus) found this in review of #220.

v2.14.0
-------

Faster XML reads and compressed input, contributed by **@bendrucker** (#212), with
follow-up hardening of streaming memory and the duck_block writer (#215, #216).

**Reads take about half the time.** Ben measured the branch against main at ``672d290`` (after
v2.12.0) over 68 benchmark cases, interleaved, with the output checked against fingerprints. The geomean
change on DuckDB 2.0 is wall -50.6%, CPU -42.5% and peak RSS -7.6%. On 1.5.6 it is wall
-51.9% and CPU -44.6%. ``bench/CLIMB.md`` records each of the 22 accepted changes, its
measurement, and the ideas that were rejected. The main changes are these:

- Streaming (SAX) builds each record as a small DOM subtree and converts it with the DOM code,
  so both paths return the same rows.
- Bind-time inference over several files (``union_by_name``, ``sample_files``) runs in
  parallel on DuckDB's task scheduler and merges in file order. The new
  ``xml_inference_threads`` setting overrides the default thread count, which is ``threads``
  lowered to fit ``memory_limit``.
- Values go straight into result vectors, and hand-written scanners replace ``std::regex``.
- In-memory parses use one libxml2 parser context per thread. The extension still sets no
  libxml2 globals.

**New: compressed input.** ``read_xml``, ``read_html`` and their ``_objects`` variants read
gzip, and zstd once the ``parquet`` extension is loaded. A new ``compression`` parameter
(``'auto'``, ``'none'``, ``'gzip'``, ``'zstd'``) overrides detection. Size limits and DOM/SAX
routing use decompressed bytes.

**Behaviour changes:**

- A plain file whose name ends in ``.gz`` now needs ``compression := 'none'`` (#212).
- Streaming reads honour ``root_element`` and ``max_depth := 0``, and keep whitespace-only
  text between inline elements, to match DOM (#212).
- A bare ``record_element`` is found by walking the tree, so a document past libxml2's
  10M-node XPath cap reads every record. A ``record_element`` that still needs XPath and hits
  the cap raises an out-of-memory error, which ``ignore_errors`` doesn't skip (#212).
- On the SAX path, one record may span at most a quarter of ``memory_limit``, counted as
  input bytes (#212). The cap also counts a record's start tag and its entity references at
  their expanded size. No single element may be buffered past it (#215).
- A SAX inference sample stops at a quarter of ``memory_limit``. A field first seen after
  that point needs ``columns`` (#215).
- Under ``ignore_errors``, the rows a SAX read holds until the file parses in full now count
  against ``memory_limit`` and can spill to disk (#215).
- ``duck_blocks_to_html`` drops attribute keys that aren't valid HTML names, and writes
  ``</script`` and ``<!--`` in ``metadata`` content as ``<\/script`` and ``<\!--`` (#216).
- ``html_escape()`` keeps the text after a NUL byte, and writes the NUL as U+FFFD (#216).

**Security.** A crafted ``duck_block`` could inject script through ``duck_blocks_to_html``,
by an attribute key or by ``metadata`` content (#216). The docs now say that the writer
escapes but does not sanitize: ``javascript:`` URLs, captured ``on*`` attributes, ``raw``
blocks and ``encoding = 'html'`` content render as given. A gzip file of under 2 MB could hold
2 to 4 times ``memory_limit`` on the SAX path (#214, fixed in #215). Claude (Opus) found both
in review. #217 tracks the remaining duck_block findings.

**Tests** re-vendor the duck_block conformance macros from duck_block_utils ``65f03cb``.

v2.13.0
-------

**Breaking change:** ``xsi:nil="true"`` elements read as empty elements (#210, thanks
**@bendrucker**). Inferred structs no longer have a ``nil`` field. A DOM ``record_element``
XPath that filters on ``@xsi:nil`` stops matching, because the attribute is removed before
selection. Filter ``b IS NULL`` in SQL instead.

v2.12.2
-------

- ``read_html_blocks`` keeps rows in file order (#201, thanks **@bendrucker**). Tests cover
  the empty-file path (#204).
- CI builds against ci-tools' shared vcpkg baseline instead of a custom pin (#209), and the
  DuckDB ``main`` canary is compile-only (#207).

v2.12.1
-------

- The SAX path discovers columns first seen after the sample, as well as widening types
  (#184, #196).
- Batch indices stay in range past 2329 files (#199, thanks **@bendrucker**).
- CI builds against the registry's v2.0.0 (#200, thanks **@bendrucker**). A test run that
  skips every file now fails instead of passing (#195).

v2.12.0
-------

Three fixes for explicit ``columns`` reads that returned a wrong value rather than an error.
Two are from **@bendrucker**.

- ``TIME`` kept the AM/PM marker: ``01:30:00 PM`` reads as ``13:30:00``, not ``01:30:00``
  (#158).
- A wrapped typed list, such as ``INTEGER[]`` over ``<n><i>1</i><i>2</i></n>``, reads each
  child as an item. It read ``[12]`` on DOM and ``[NULL]`` on SAX.
- ``TIMESTAMP`` no longer drops a time zone name on DuckDB v2.0 (#194).

**Behaviour change:** inputs that returned a wrong value now raise an error. Examples are
``13:30:00 PM``, ``01:30:00PM``, ``1:30 PM`` and a ``TIMESTAMP`` with a zone name. Under
``ignore_errors`` they read as NULL.

v2.11.0
-------

XML correctness across the DOM and SAX readers, contributed by **@bendrucker** in three PRs.

- DOM and SAX agree on empty ``STRUCT``/``LIST`` elements, ``nullstr`` on struct fields,
  attribute-bearing scalars, prefixed children under ``namespaces := 'keep'``, and
  ampersands in attribute values.
- Inference keeps attributes on nested elements. An attribute-only element infers as a
  ``STRUCT`` of its attributes, where it used to be ``XML``. ``text_key`` is filled, empty
  elements infer as unknown, and mixed-content text is kept.
- XPath returns scalar results instead of an empty list. ``parse_xml`` raises on malformed
  input when columns are explicit. ``attr_mode := 'discard'`` works on both paths.
- ``read_xml`` reads well-formed files over the 16 MiB SAX threshold, which v2.10.0 rejected
  (#191).

**Behaviour change:** some inferred schemas change, as for the attribute-only element above.

**Build:** the community registry now builds against DuckDB v2.0 by default and v1.5.6 as a
variant, and CI follows that layout.

v2.10.0
-------

- New ``xml_extract_text_each(xml, context_path, relative_path)``. It returns one value per
  context node, with ``NULL`` where the relative path is absent, so parallel calls line up
  under ``unnest``. The README shows ``record_element`` as the usual better answer.
- Docs: under streaming, the column set comes only from the first ``sample_size`` records
  (#184, fixed in v2.12.1).
- A dispatch-only ``duckdb-legacy-build`` CI job builds for the previous stable DuckDB.
- Carries v2.9.5, which was tagged but never registered.

v2.9.5
------

No user-facing change. The duck_block vocabulary is re-vendored from duck_block_utils v3.5.0
(``e00db698``), which adds ``TYPE_DOCUMENT``, ``ATTR_ID`` and ``ATTR_NAME``. ``SPEC_VERSION``
stays ``1.4``. The ``v2.0-cyanoptera`` CI leg became advisory. This release was not
registered, so v2.10.0 carries it.

v2.9.4
------

- SAX sets ``XML_PARSE_HUGE``, so very large or deeply nested documents parse. A parse
  failure reports libxml2's message, code and byte offset.
- Under SAX, ``sample_size <= 0`` runs a full-file pass that widens a column to ``VARCHAR``
  when a value outside the sample doesn't fit its type.

v2.9.3
------

No GitHub release notes. The tag has three merges: the DuckDB submodule moves to v1.5.6
(#170), webbed's functions carry descriptions in ``duckdb_functions()`` (#169), and the
automated review on #165 and #166 is addressed (#167).

v2.9.1
------

Bug-fix release: four reported defects, one external contribution, and the vendored
duck_block vocabulary moved to spec 1.4. **Three of these change behaviour** -- unusual for a
patch release, so they are named first.

**Behaviour change: SAX streaming now preserves CDATA sections, comments and processing
instructions.** A nested XML fragment captured through streaming lost all three, while the
same document read through the DOM path kept them -- four of five cases diverged (#158).
libxml2 discards callbacks that are not registered, so comments and processing instructions
never reached the reader at all, and ``cdataBlock`` delegated to ``characters``, flattening
the section framing. The DOM serializer is this extension's reference, so SAX now matches it.
**Anything matching streamed fragment output byte-for-byte will see different bytes.** Scalar
text columns are unchanged: a CDATA section still contributes its unwrapped content there, and
comments and processing instructions still contribute nothing.

**Behaviour change: malformed XML now fails closed under SAX.** The streaming path recovered
into partial data where the DOM path raised; it now raises as well, and with
``ignore_errors := true`` an invalid file contributes no rows rather than a truncated prefix
(#152, external contribution).

**Behaviour change: a column mixing boolean and numeric text now infers VARCHAR.** ``1`` and
``true`` in the same column inferred INTEGER and then failed the scan on ``true`` (#160).
Sample types were unified on DuckDB's *value* cast lattice, where BOOLEAN casts to INTEGER --
but the samples are *text*, and no integer lexeme spells ``true``, so inference produced a
type that could not read the data it was inferred from. A boolean lexeme mixed with anything
else now widens to VARCHAR and keeps both spellings, which is what DuckDB's own CSV sniffer
answers for the same input. Numeric promotion (``INTEGER`` -> ``BIGINT`` -> ``DOUBLE``),
homogeneous boolean columns, and ``0``/``1`` as integer lexemes are all unchanged.

**Fix: datetime formats now reach nested and repeated values.** ``datetime_format`` was
applied only to top-level scalar columns, so a date inside a STRUCT field or a repeated
element was *typed* temporal by inference and then parsed with default ISO rules, yielding
NULL or aborting the scan (#159). The column's format is now threaded through nested
extraction, and where no format was ever recorded the conversion retries against the same
candidate list inference used. Nothing that previously parsed changes meaning.

On an ambiguous value, extraction declines rather than guesses. Inference eliminates
candidates across every sample in a column, so one unambiguous ``25/12/2024`` settles that
column as day-first; a single nested value cannot repeat that elimination, and the built-in
list holds both ``%m/%d/%Y`` and ``%d/%m/%Y``. Rather than read ``01/02/2024`` as 2 January
while the same extension reads identical data as 1 February at top level, an ambiguous nested
value raises the conversion error it already raised before this release. Naming a format
resolves it -- the presets are single-candidate (``'us'`` is ``%m/%d/%Y``, ``'eu'`` is
``%d/%m/%Y``).

**Tests: the DuckDB 2.0 fallible contract is now guarded by error class, not message.** No
function was mismarked (#156): every scalar that can throw an execution error already declared
it. But DuckDB 2.0 rewrites an unmarked function's throw into an ``INTERNAL Error`` that
*quotes the original message*, so an expectation matching only message text passed either way
and could not detect a lost ``SetFallible()``. Expectations now pin the
``Invalid Input Error:`` class prefix on all five reachable throw sites. The technique has a
limit worth recording: ``IOException`` and ``BinderException`` are never rewritten, so no
expectation can guard an IO-throwing function's declaration however it is written.

**Vendored duck_block vocabulary at spec 1.4** (upstream ``95a84e6``), up from the 6.5-era
numbering vendored for v2.9.0, and adding ``PREDICATE_REVISION``. Verified in sync with
upstream by name and value.

**Build: the duckdb submodule is pinned at the v1.5.5 tag** (``d8cdaa33fd``). v2.9.0 was built
against an untagged development commit. CI now asserts that the pin equals the shipped tag,
treats the v2.0 line as a gate, and runs an advisory canary against DuckDB ``main``.

v2.9.0
------

**Behaviour change: attribute capture is now a parameter, and** ``class`` **is opt-in.**

``read_html_blocks`` kept ``id`` and ``class`` on ``div``/``section``, kept only ``id`` on
headings, and dropped both on everything else (#142). There were no tiers -- three copy sites
written at different times -- and the writer mirrored them, so read-then-write silently
destroyed attributes the source had.

- ``capture_attributes := 'default' | 'classes' | '*' | true | false | [...]`` on
  ``html_to_duck_blocks``, ``read_html_blocks`` and ``parse_html_blocks`` governs which source
  attributes are copied onto **every** element, block and inline. Default:
  ``['id', 'name', 'href', 'src']``.
- ``<a name="...">`` -- the pre-HTML5 anchor -- is now captured as ``name``. It was dropped
  outright before, so a legacy anchor was indistinguishable from a bare ``<a>``.
- ``duck_blocks_to_html`` renders captured attributes back on every element, and an anchor
  with no ``href`` no longer renders ``href=""``.
- **``class`` is no longer captured by default** -- it is opt-in via ``'classes'``. This
  changes ``div``, ``section`` and ``span``, which captured it unconditionally before.
  Downstream, **HTML → Pandoc AST conversion through** ``duck_block_utils`` **loses class
  unless requested**, because Pandoc encodes semantic structure in classes.
- Vocabulary keys (``role``, ``heading_level``, ...) are reserved: never copied from the
  source, so ``'*'`` cannot forge them.

**DuckDB 2.0 ready.** Every scalar that can throw now declares it (``SetFallible``), which
DuckDB 2.0 enforces at runtime; the port that builds against both 1.5 and 2.0 (#139) is in; and
the canary against DuckDB ``main`` is green on every platform, with tests passing on Linux,
Windows and macOS. Community-extensions builds every release against 2.0, so this is what makes
the release possible rather than a feature of it.

**DuckDB submodule at v1.5.5**, up from v1.5.4; CI builds against ``v1.5.5``.

**duck_block vocabulary at spec 6.5**, vendored from upstream ``cfd8e28``. ``FIELD_FILENAME``
and ``FILENAME_IDX`` come from the header rather than local literals. The drift check learned a
third state, AHEAD, for a copy vendored from a commit upstream has not merged yet.

**``filename`` on** ``read_html_blocks`` **is now trailing, and takes core's forms.**

- The column now comes **after** ``element_order``, not first. duck_block spec 6.4 keys
  8-field acceptance on the exact type -- seven canonical fields, then ``filename VARCHAR`` --
  so the old leading position (``STRUCT(filename, kind, ...)``) did not bind against
  ``duck_block_utils`` at all. The emitted type string is now asserted in the suite.
- ``filename := true`` adds a ``filename`` column. ``filename := 'src_path'`` adds it under
  that name, as ``read_csv``/``read_json``/``read_parquet`` do -- **but a renamed column is
  not the accepted 8-field type and will not bind as duck_blocks** (``list(b)`` into any
  ``duck_block_utils`` function fails). This is the one place matching core diverges from
  the vocabulary, which prefers the boolean form; use ``true`` when the rows feed
  ``duck_block_utils``.
- ``include_filepath`` and ``file_path`` are deprecated aliases, kept for one release.

**Consumers accept the 8-field duck_block** (spec 6.4). ``duck_blocks_to_html`` and every
other consumer now bind the widened shape -- the canonical seven fields, then
``filename VARCHAR`` -- so ``list(r)`` of ``read_html_blocks(..., filename := true)`` rows
feeds a consumer directly. Acceptance is a registered implicit cast to the 7-field type
(the same mechanism as ``duck_block_utils``); functions keep returning the 7-field shape.
The source type is exact on purpose: a leading, renamed, ninth or wrongly-typed extra
field is still a binder error, because every consumer reads the struct by index and a
lenient match would have read a misplaced ``filename`` as ``kind``, silently.

v2.8.2
------

A bugfix release for the ``duck_block`` reader and writer. Behavioural
corrections against a spec that moved -- no new public surface, so the function
list is unchanged.

**Fixed**

- **Containment.** ``html_to_duck_blocks()`` selected blocks with an XPath
  descendant query, which cannot express containment. ``<blockquote>`` and
  ``<figure>`` emitted their children *and* themselves; ``<dl>`` produced zero
  blocks; ``<section>`` and ``<details>`` flattened; ``<img>`` inside ``<p>``
  emitted twice; ``<td>`` and ``<li>`` content duplicated. The XPath is replaced
  by a recursive walk with a container/leaf distinction.
- **Dropped content.** ``<title>`` and ``<meta>`` were dropped entirely; nested
  lists corrupted text (``["outerinner"]``); ``<ol start>`` was ignored; loose
  text was dropped in mixed containers.
- **Inline formatting.** Unmapped inline elements lost their identity, and
  nested formatting emitted ``<strong></strong>`` with the text spilled outside.
- **Metadata.** Emitted at ``level`` NULL and ahead of the body, where it
  rendered as body prose.

**Metadata position follows the source** (duck_block spec v1.1)

.. list-table::
   :header-rows: 1
   :widths: 40 30 30

   * - Where it is in the source
     - Emitted
     - ``attributes['role']``
   * - Frontmatter before the body
     - first, ``element_order`` 0
     - ``'frontmatter'``
   * - Frontmatter after the body
     - appended
     - ``'tailmatter'``
   * - ``<title>``/``<meta>`` (in ``<head>``)
     - appended
     - *absent*

Frontmatter is ``kind = 'block'``, so filtering on ``kind = 'block'`` alone does
not exclude it. Use ``kind = 'block' AND element_type <> 'metadata'`` for body
content.

**Vocabulary**

- Vendored ``duck_block`` vocabulary at upstream ``b3b1e26``
  (``SPEC_VERSION`` 6.3), verified against upstream by name *and* value --
  a rename is a compile error, but a changed value would compile clean and
  silently stop matching. ``make check-vocabulary`` runs the check.
- ``duck_block_spec_version()`` reports 6.3; the public spec name is v1.1.
  Those axes are deliberately separate.

**Documentation**

- The reference documented ``block_type`` and ``block_order`` -- field names the
  struct has never had, so ``SELECT b.block_type`` copied from the docs failed
  with a binder error. Corrected, along with ``kind`` (previously undocumented),
  the content rule, structural lists, and metadata.
- ``make check-docs`` executes every SQL example against the built extension:
  105 examples, 99 running clean, 0 broken.

3828 assertions across 100 test cases.

v2.8.1
------

Adds first-class HTML block table functions and migrates JSON codecs to
``yyjson``.

**Changes**

- **First-class table functions.** Added ``read_html_blocks`` and
  ``parse_html_blocks`` table functions matching ``read_markdown_blocks`` and
  aligning with ``duck_block_utils``.
- **CSS and script isolation.** Filter out non-content tags (``<style>``,
  ``<script>``, ``<noscript>``, ``<template>``, ``<svg>``) from block text and
  inline elements while preserving frontmatter scripts.
- **yyjson migration.** High-performance JSON codecs replacing bespoke
  tokenizers.

v2.8.0
------

Native yyjson codecs for HTML tables and JSON-to-XML.

Replaced regex-based string extraction, bracket counting, and custom JSON
parsers (~990 lines) with DuckDB's bundled ``yyjson`` library.

**Highlights**

- **HTML ↔ table JSON conversion.** ``PandocTableToHtml``, ``TableJsonToHtml``,
  ``ListItemsToJson``, and ``TableToJson`` now use native ``yyjson_val``
  traversal and ``yyjson_mut_doc`` emission.
- **JSON-to-XML parsing.** ``XMLUtils::JSONToXML`` rewritten using
  ``yyjson_read`` and clean recursive XML DOM tree generation.
- **Full test pass.** All 94 test suites (3,155 assertions) passing cleanly.

v2.7.0
------

A correctness release covering five reported issues. The headline is that
``html_extract_*`` functions now accept plain ``VARCHAR`` without an explicit
``::HTML`` cast, and that a malformed XPath now raises instead of silently
returning an empty result. Shippable artifacts continue to build against the
**DuckDB v1.5.4** release tag.

Two of these change behavior in ways worth reading before upgrading: the XPath
change (Issue #134) and the ``html_extract_tables_json`` return type
(Issue #130).

**Behavior changes (review before upgrading)**

- **Malformed XPath now raises.** ``xmlXPathEvalExpression`` returns NULL for
  two unrelated reasons: the expression failed to **parse**, and the
  expression parsed but could not be **evaluated**. All 33 call sites guarded
  with ``if (xpath_obj)`` and fell through to an empty result, so a typo, an
  unclosed bracket, or a CSS selector passed by mistake was indistinguishable
  from a valid expression that legitimately matched nothing. Compiling before
  evaluating separates the two cases:

  .. list-table::
     :header-rows: 1

     * - expression
       - result
     * - ``//h2``
       - ``[Two]`` — unchanged
     * - ``//h2[``
       - now raises ``Invalid XPath expression: '//h2['``
     * - ``this is not xpath``
       - now raises
     * - ``h2``
       - ``[]`` — valid XPath, correctly matches nothing
     * - ``//gml:posList`` (undeclared prefix)
       - ``[]`` — unchanged

  A query that silently returned empty because the expression was malformed
  now raises ``Invalid Input Error``. That is the point of the change — an
  empty result meaning "your query is wrong" and one meaning "no matches" are
  different facts — but it will surface expressions that were quietly broken.
  An undeclared namespace prefix keeps returning empty: that case fails at
  evaluation, not at parse, and the distinction is pinned by tests so it
  cannot regress. Not addressed: ``count(//h2)`` still returns ``[]`` because
  the result is a number rather than a node-set. (Issue #134)
- **Fixed-shape return type.** ``html_extract_tables_json``'s
  content-dependent ``rows`` field is replaced by a fixed-shape
  ``table_json VARCHAR``, so the type no longer depends on the document.
  Callers destructure it with the JSON functions:

  .. code-block:: sql

     SELECT html_extract_tables_json(page)[1].table_json ->> '$.records[0].h';

  In practice nothing could have depended on the old shape — every access to
  it raised (see Bug Fixes below). (Issue #130)

**New Features**

- **VARCHAR accepted directly.** Every ``html_extract_*`` function previously
  required an explicit ``::HTML`` cast, so the obvious form failed:

  .. code-block:: sql

     SELECT html_extract_text(content, '//h2') FROM read_text('page.html');
     -- No function matches ... candidates: html_extract_text(HTML, VARCHAR)

  VARCHAR overloads are now registered alongside the ``HTML`` ones; existing
  ``HTML``-typed calls are unchanged. (Issue #129)
- **Footer rows are now modelled.** A footer row was either silently dropped
  by ``html_to_duck_blocks`` or silently relabelled as data by
  ``html_extract_table_rows``, neither distinguishable from a table with no
  footer. ``html_extract_table_rows`` now reports ``row_type = 'footer'``.
  (Issue #131)

**Bug Fixes**

- Fixed ``html_extract_tables_json`` being effectively unusable — two faults,
  both reachable from a two-line document: a table with no ``<th>`` raised
  ``INTERNAL Error: Value::LIST(values) cannot be used to make an empty list``
  (an INTERNAL error is an assertion failure and should not be reachable from
  input); and the declared return type never matched the value, since the
  ``rows`` field's element type was derived from the table's own header names
  but a scalar function's return type is fixed at bind time — any cast,
  ``len()``, or field access failed with ``Mismatch Type Error`` or
  ``Could not find key "metadata" in struct``. (Issue #130)
- Fixed invalid JSON for control characters — ``EscapeJsonString`` escaped
  only ``"``, ``\``, ``\n``, ``\r`` and ``\t``; every other control character
  was copied through verbatim, and JSON forbids unescaped bytes below
  ``0x20``. A table or list block built from HTML containing one — a vertical
  tab, say — carried content that was not valid JSON. All C0 control
  characters are now ``\uXXXX``-escaped. (Issue #132)

**CI**

- The DuckDB-``main`` canary shared a job name with the shippable build, so an
  expected upstream breakage read as a failing required check on every pull
  request. It now runs only on ``main`` and on manual dispatch, and is named
  as advisory.
- The format check, which had been commented out entirely, is re-enabled.

v2.6.1
------

Fixes to ``html_to_duck_blocks`` structured output.

**Bug Fixes**

- **Nested inline formatting preserved.** ``<b>x <i>y</i></b>`` previously
  flattened to one ``bold`` inline (dropping the inner ``<i>``); now nested
  formatting (bold links, emphasis-in-strong, code-in-link) is emitted as
  structured ``kind='inline'`` children — a wrapper with nested elements
  becomes a container followed by its children at ``level+1``.
- **NULL container content**, matching the ``duckdb_markdown`` /
  ``duck_block_utils`` spec convention.
- **Aligned level convention.** Top-level blocks are depth 1, direct inlines
  are level 2, and nested elements are level+1; blockquote keeps its own
  nesting depth.

**Testing**

- Verified end-to-end with ``duck_block_utils``' renderer. Full suite green
  (3104 assertions).

v2.6.0
------

A multi-file release. ``read_xml`` / ``read_html`` now process a glob or list of files
**across threads** (order-preserving), and schema inference samples **multiple files** by
default instead of only the first — so a column or wider type that appears only in a later
file is no longer missed. Shippable artifacts still build against the **DuckDB v1.5.4**
release tag.

**Behavior changes (review before upgrading)**

- **Multi-file schema inference samples several files by default.** ``read_xml`` / ``read_html``
  over a glob or list previously inferred the schema from the *first file only*; they now
  sample up to ``sample_files`` files (**default 8**) and merge the result, using the same
  machinery as ``union_by_name``. Consequences: the inferred schema may now include columns /
  wider types that only appear in files 2–8; and reading ``[invalid, valid]`` with
  ``ignore_errors`` now recovers a real schema from the valid file rather than falling back to
  the raw ``xml`` / ``html`` column. ``sample_files := 1`` restores the exact first-file-only
  behavior; ``sample_files := -1`` samples every file. For file sets at or below the sample
  bound, the default now matches ``union_by_name`` — the latter remains the unbounded
  "scan every file" form (it still differs for globs larger than the bound). (Issue #124)
- **Glob matches are sorted lexicographically.** A glob (e.g. ``read_xml('*.xml')``) now yields
  files in deterministic, filesystem-independent order. This is the order preserved across
  threads *and* the order in which the first ``sample_files`` files are chosen for inference. An
  explicit list of paths keeps the order you provide. (Issue #72)

**New Features**

- **Multi-file parallelism.** ``read_xml`` / ``read_xml_objects`` / ``read_html`` /
  ``read_html_objects`` process a glob or list of files across threads — one worker per file —
  instead of single-threaded (``MaxThreads()`` was hardcoded to 1). Output stays in file order
  regardless of thread count via DuckDB's batch-index reassembly. Per-file cursor state moved
  from the global state into a new per-thread ``XMLReadLocalState``; single-file reads are
  unchanged (one file → one worker → the existing serial path, incl. the 2–4 GiB whole-document
  path). (Issue #72)
- **Bounded multi-file schema sampling** via the new ``sample_files`` parameter (default 8),
  making inference robust to columns/types beyond the first file without opening an entire glob.
  (Issue #124)

**Internal**

- ``vcpkg.json`` manifest version → 2.6.0.
- New tests: ``test/sql/xml_multifile_parallelism.test`` (forced-parallel order/parity/filename
  attribution) and ``test/sql/xml_multifile_schema_inference.test`` (multi-file column/type
  pickup; written test-first to pin the prior bug). Three existing tests updated to assert the
  improved default and use ``sample_files := 1`` as the narrow baseline.

v2.5.0
------

A security-hardening release. XML/HTML parsing is now XXE-safe and non-networked
by default; the >2 GiB whole-document fix is completed for the remaining HTML
parse sites; libxml2 error handling is made thread-safe by construction; and
Windows (MSVC) CI is re-enabled. Shippable artifacts continue to build against
the **DuckDB v1.5.4** release tag; the submodules now track the ``v1.5-variegata``
branch for development. All platforms green (89 test cases / 2925 assertions),
including the re-enabled ``windows_amd64`` MSVC job.

**Behavior changes (review before upgrading)**

- **External entity resolution is disabled by default (XXE-safe).** A document
  containing an external ``SYSTEM``/``PUBLIC`` entity — e.g.
  ``<!ENTITY x SYSTEM "file:///etc/passwd">`` or an ``http://`` URL — no longer
  fetches the referenced file/URL; the reference resolves to nothing. Parsing also
  runs with ``XML_PARSE_NONET`` / ``HTML_PARSE_NONET`` so no network access is
  attempted on a document's behalf. This closes an XXE/SSRF exposure and is a
  semantic change for the (unsafe) case of relying on external-entity inlining;
  internal entities within libxml2's DoS limits are unaffected. (Issue #115, PR #118)

**Security / hardening**

- Fail-closed external-entity loader installed at every parse site
  (``EnsureSecureParsing()``), composed with ``*_NONET``. (PR #118)
- New adversarial/security test coverage: an XXE canary (referenced file must never
  appear in extracted text), bounded entity expansion (billion-laughs stays capped),
  deep-nesting rejection, and truncated/bad-encoding/unclosed inputs rejected cleanly
  (``test/sql/adversarial_xml.test``, ``test/sql/xxe_external_entity.test``). (PR #117, #118)
- libxml2 error handling no longer mutates shared global state: the removed
  ``xmlSetStructuredErrorFunc`` global is replaced by per-context handlers
  (``xmlXPathSetErrorHandler``), eliminating a cross-thread race in the in-process
  multi-threaded scalar paths. (PR #119, follow-up to Issue #7)

**Bug Fixes**

- **>2 GiB HTML documents.** The remaining whole-value HTML parse sites
  (``html_to_duck_blocks``, ``HTMLUnescape``) used ``htmlReadMemory``, whose ``int``
  length parameter overflowed above INT_MAX (~2.147 GiB). Both now parse via the
  IO-based ``htmlReadIO`` through a shared ``src/include/xml_in_memory_reader.hpp``
  reader, completing the large-document fix started for XML in v2.4.0 (#103/#112).
  The ceiling remains DuckDB's 4 GiB single-value cap. (Issue #115, PR #117)

**Build / dependencies**

- Submodules now track the ``v1.5-variegata`` branch (``duckdb`` → ``b155d6f``,
  ``extension-ci-tools`` → ``72e76e9``). The ``duckdb-stable-build`` distribution job
  keeps ``duckdb_version`` / ``ci_tools_version`` = **v1.5.4** (the release tag), because
  branch-tip ``-dev`` builds produce non-loadable extensions. ``duckdb-next-build``
  (DuckDB ``main``) is unchanged. (Issue #107, PR #121)
- **Windows re-enabled.** ``windows_amd64`` (MSVC) is built and tested again in both
  build jobs; ``windows_amd64_mingw`` stays excluded (the cp1252 reporter crash is
  mingw-specific). (PR #121)

**Docs**

- README gains a "Security & Trust Model" section documenting the XXE-safe posture,
  entity handling, the libxml2 DoS limits, and the 4 GiB single-value cap. (PR #117)
- Refreshed stale test statistics (89 suites / 2900+ assertions) and DuckDB version
  references (v1.5+) across README and the Sphinx docs.

**Internal**

- ``vcpkg.json`` manifest version → 2.5.0.
- GitHub-issue test coverage: NULL-safe SAX/DOM list equivalence
  (``IS NOT DISTINCT FROM``) so nested-type ``NULL = NULL`` semantics don't produce a
  false canary failure against DuckDB ``main``. (Issue #77, PR #120)

v2.4.0
------

A feature-and-robustness release. ``read_xml`` type detection now catches
out-of-sample outliers by default (the pragmatic part of issue #102 "C"); the XML
serializers emit consistent literal-UTF-8 / DOM-parity output; whole-document reads
work past the old 2 GiB barrier (up to DuckDB's 4 GiB single-value cap); and the
stable build moves to **DuckDB v1.5.4** (Issue #107).

**Behavior changes (review before upgrading)**

- The default ``sample_size`` for ``read_xml`` / ``read_html`` / ``parse_xml`` /
  ``parse_html`` is now **10240** (was 50). A value beyond the first 50 records that
  doesn't fit the type inferred from the earlier rows — e.g. ``'24 495,40 Kč'`` after a
  run of integers — is now seen during inference, so the column widens to VARCHAR and
  the value is preserved, with no options set. Previously such a value aborted the scan
  (or required ``sample_size``/``ignore_errors``/``all_varchar``). (Issue #102)
- The larger window applies to both inference paths, though ``sample_size`` means
  slightly different things in each: the DOM path caps the number of sampled *values
  per field*, while the SAX streaming path caps the number of *records* read into the
  inference prefix. Either way the effective window grows from 50 to 10240, trading a
  larger prefix for correctness on real-world files. ``sample_size`` still overrides it
  per call; ``sample_size := -1`` samples every value on the DOM path (the SAX path
  treats a non-positive value as the finite 50-record fallback).

**New Features**

- **Large XML/HTML documents (2 GiB – 4 GiB).** ``read_xml`` / ``read_xml_objects`` /
  ``read_html`` previously failed on documents larger than ~2 GiB (e.g. the ~2.8 GiB Czech
  justice bulk register) with ``Invalid argument`` (macOS) or ``contains invalid XML``
  (Linux), even with ``maximum_file_size`` raised above the file size. Two independent
  ~2 GiB barriers are fixed: the whole-file read is now chunked (``ReadFileFully``, ≤1 GiB
  per call, advancing by the bytes actually returned), and ``XMLDocRAII`` parses via the
  IO-based ``xmlCtxtReadIO`` / ``htmlReadIO`` instead of ``xmlCtxtReadMemory`` /
  ``htmlReadMemory`` (whose ``int`` length parameter overflowed above INT_MAX). No
  ``XML_PARSE_HUGE`` — the libxml2 DoS limits from the v2.2.0 hardening are preserved. The
  new ceiling is DuckDB's 4 GiB single-value cap; larger inputs still need record-level
  streaming via ``read_xml``. (Issue #103, PR #112; read fix based on @onnimonni's #103)

**Bug Fixes — serialization consistency**

- ``xml_extract_elements(...)`` / ``XMLFragment::VARCHAR`` now serialize non-ASCII text as
  literal UTF-8 instead of escaping every non-ASCII character to a numeric character
  reference (``ö`` → ``&#xF6;``). The encoding-less fragment serializer is switched to
  ``xmlDocDumpFormatMemoryEnc(..., "UTF-8", 0)``, matching the ``read_xml`` reader capture
  and ``xml_extract_text``. (Issue #108, PR #110 by @marcel-more)
- ``to_xml`` / ``xml`` (and the ``LIST`` / ``STRUCT`` forms) likewise now keep non-ASCII text
  literal rather than NCR-escaping it. As a result the XML declaration these emit now states
  the encoding explicitly — ``<?xml version="1.0" encoding="UTF-8"?>`` instead of
  ``<?xml version="1.0"?>`` — so consumers that exact-string-match the declaration should
  update. (Follow-up to #108 / #110)
- SAX streaming now serializes control characters in captured raw XML the same way the DOM
  path does: a carriage return becomes ``&#13;`` in text content, and CR/LF/TAB become
  ``&#13;`` / ``&#10;`` / ``&#9;`` in attribute values (XML 1.0 §2.11 / §3.3.3). Previously
  the SAX path emitted a raw CR byte, so a captured-subtree ``VARCHAR`` was not byte-identical
  across reader modes and could silently break downstream ``\s``-based text processing.
  (Issue #109, PR #111 by @marcel-more)

**Known limitations / next**

- This is the *large-default* form of #102 "C", not unconditional runtime widening: an
  outlier past an explicitly-set, too-small ``sample_size`` still errors (or NULLs under
  ``ignore_errors``). True runtime VARCHAR widening remains the tracked follow-up — the
  ``XmlUncastableValue`` chokepoint is in place (see
  ``test/sql/issue_102_runtime_widening.test.future``).

**Build / dependencies**

- Stable build moved to **DuckDB v1.5.4**: ``duckdb`` submodule → ``08e34c4`` and
  ``extension-ci-tools`` → ``b777c70`` (v1.5.4), with the ``duckdb-stable-build`` CI pins
  (``duckdb_version`` / ``ci_tools_version`` / the reusable workflow ref) and the WASM
  artifact names bumped to match. Resolves the missing v1.5.4 community-extensions build.
  The ``duckdb-next-build`` (DuckDB ``main``) job is unchanged. (Issue #107)

**Internal**

- ``vcpkg.json`` manifest version → 2.4.0.
- New test fixture ``test/xml/schema_inference/issue_102_large_default.xml`` (60 ints then
  one ``'24 495,40 Kč'`` at position 61) with positive (bare call widens to VARCHAR) and
  negative (``sample_size := 50`` reverts to the clear pre-change error) cases in
  ``test/sql/issue_102_out_of_sample_cast.test``.

v2.3.0
------

Makes ``read_xml`` type detection robust to out-of-sample values, matching
``read_csv``'s recovery instead of aborting the scan. No DuckDB submodule bump
(stays on v1.5.3).

**New Features**

- ``sample_size`` now actually controls type detection. The option existed but was
  ignored — the sniffer hardcoded a 20-value window — so a non-numeric value
  beyond the first 20 was never seen and the column mis-typed. It is now honored by
  ``read_xml`` / ``read_html`` / ``parse_xml`` / ``parse_html`` across every
  detection path. ``sample_size := -1`` samples every value (always-correct
  detection); the default window is 50. (Issue #102)

**Bug Fixes**

- ``read_xml`` no longer hard-fails when a value outside the type-detection sample
  doesn't match the inferred type — e.g. ``'24 495,40 Kč'`` after a run of integers
  raised ``Could not convert string ... to INT32`` and aborted the whole query.
  An out-of-sample / uncastable value now degrades safely: with
  ``ignore_errors := true`` it becomes NULL and the scan continues; otherwise it
  raises a clear, actionable error naming the value, the inferred type, and the
  remedies (``sample_size``, ``all_varchar``, ``ignore_errors``). Applies to
  numeric and ``TIME`` / ``TIME_TZ`` columns. (Issue #102)

**Behavior changes (review before upgrading)**

- A numeric/temporal column with a value beyond the detection sample now widens
  (larger ``sample_size``), NULLs the value (``ignore_errors``), or errors with a
  clear message — previously it aborted with a generic cast error.
- Under ``ignore_errors := true``, a value that cannot be cast to a column's
  inferred type is now skipped (NULL) instead of aborting the file.

**Internal**

- ``vcpkg.json`` manifest version → 2.3.0.

**Known limitations / next**

- The SAX streaming inference path has its own sampling and is unchanged here.
- Runtime VARCHAR widening (preserve an out-of-sample value with no options set,
  like ``read_csv``) is a tracked follow-up; the ``XmlUncastableValue`` chokepoint
  is in place (see ``test/sql/issue_102_runtime_widening.test.future``).

v2.2.1
------

A patch release: the DuckDB-WASM build now loads, plus a SAX streaming
attribute-parity fix. No DuckDB submodule bump (stays on v1.5.3).

**Bug Fixes**

- Fixed the DuckDB-WASM build installing but failing to load — libxml2 (and its
  ``zlib`` dependency) were not linked into the ``emcc -sSIDE_MODULE=2`` side
  module, so their symbols were left unresolved and the ``.wasm`` failed to load.
  ``target_link_libraries`` is ignored by that separate emcc link step; both
  archives are now passed via ``LINKED_LIBS``. (Issue #96)
- Fixed SAX streaming dropping the attributes of a record's repeated nested child
  elements — a ``LIST<STRUCT(@attr…)>`` streamed back as ``[NULL, NULL]`` while the
  DOM path returned the attribute values. Each direct child's own attributes are
  now carried through the fragment extractor, restoring DOM/SAX parity.
  (Issues #97, #98)

**Testing**

- Added a ``test/wasm/`` regression suite wired into CI as the ``wasm-load-test``
  job: a runtime-free static symbol check (hard gate — libxml2/zlib must be linked
  into the side module, not left unresolved) plus a duckdb-wasm live load test.
  The reusable distribution workflow builds the ``.wasm`` but never loads it, which
  is why #96 shipped green.
- Added ``test/sql/sax_nested_child_attr_parity.test`` (DOM/SAX parity for the
  repeated-nested-attribute case); native suite at 83 cases / 2875 assertions.

**Internal**

- ``vcpkg.json`` manifest version → 2.2.1.

v2.2.0
------

A large correctness and security release: memory-safety, injection, and
denial-of-service fixes across the scalar functions and parsers, ``read_xml``
schema-inference fixes, faithful ``parse_html`` whitespace handling, and
forward-compatibility with current DuckDB ``main``. No DuckDB submodule bump.

**Security**

- Vector memory safety — twelve scalar functions plus ``ConvertList/StructToXML``
  indexed raw ``FlatVector`` data by row, corrupting the heap on NULL, constant, or
  dictionary-encoded inputs; they now use ``UnifiedVectorFormat`` with NULL-in/NULL-out
  semantics (Issue #86)
- Fixed markup injection in ``xml_wrap_fragment`` — the wrapper name is now validated
  with ``xmlValidateName`` plus an embedded-NUL guard (Issue #89)
- Fixed markup injection in ``to_xml`` — the ``node_name`` argument and STRUCT field
  names are now validated before being emitted into ``xml``-typed output (Issue #93)
- Fixed memory disclosure in ``read_xml`` — with ``ignore_errors:=true`` and the
  single-column fallback schema, rows left output slots uninitialized and returned
  stale heap bytes; a shared ``EmitRow`` helper NULL-fills every column (Issue #87)
- Fixed denial of service in ``duck_blocks_to_html`` — malformed Pandoc-table JSON
  could hang the parser indefinitely; the parse loops now guarantee forward progress
  and no longer read past the end of truncated input (Issue #90)

**Bug Fixes**

- Fixed valid XML mislabeled invalid under ``threads > 1`` — ``IsValidXML`` gated on a
  process-global parse-error flag; validity is now decided per-thread (Issue #83)
- Distinguished libxml2 out-of-memory from malformed input — a transient
  ``XML_ERR_NO_MEMORY`` was reported as invalid XML and dropped under ``ignore_errors``;
  it now raises ``OutOfMemoryException`` (propagated through ``XMLDocRAII`` moves)
  (Issues #84, #94)
- Fixed ``parse_html`` whitespace handling — significant inline whitespace was deleted
  and ``script``/``style``/CDATA content mangled; whitespace is now normalized on the
  parse tree, preserving ``pre``/``textarea``/``script``/``style``/CDATA verbatim
  (Issues #88, #91)

**read_xml Schema Inference** (Issue #87)

- Integer columns now widen INTEGER → BIGINT → DOUBLE by value range (was INT32, then
  threw at extract time)
- ``attr_mode:='prefixed'`` columns now extract correctly (prefix stripped on lookup)
- DESCRIBE column order is now deterministic (first-seen document order, DOM and SAX)
- Locale-independent numeric parsing via strict ``TryCast``; ``inf``/``nan`` infer VARCHAR

**Compatibility**

- DuckDB ``main`` ``duckdb::Identifier`` change absorbed via ``duckdb_compat.hpp``
  (no-op against the pinned v1.5.3 build) (Issue #92)

**Testing**

- 2866 assertions across 82 test cases; new ``vector_safety``, injection-validation,
  schema-inference, ``parse_html_whitespace``, robustness, concurrency-race, and
  out-of-memory suites

**Internal**

- ``vcpkg.json`` manifest version → 2.2.0

v2.1.1
------

**Bug Fixes**

- Fixed ``xml_to_json`` emitting malformed JSON for values containing quotes or C0
  control characters, so output could not round-trip through ``CAST(... AS JSON)``;
  a new ``EscapeJSONString`` helper escapes ``"``, ``\``, and the C0 range per RFC 8259
  while leaving valid raw characters and UTF-8 untouched (Issue #78)

**Compatibility**

- Restored ``duckdb-next-build`` against current DuckDB ``main`` (private ``bind_info``,
  ``ForceMaxLogicalType`` signature change, strict named-argument matching); all changes
  are no-ops against the pinned v1.5.3 build

**Internal**

- ``vcpkg.json`` manifest version → 2.1.1

v2.1.0
------

**New Features**

- STRUCT widening in ``read_xml(union_by_name:=true)`` — cross-file STRUCT shape
  disagreements previously collapsed to VARCHAR; ``MergeXMLColumnType`` now recursively
  unions STRUCT fields and LIST element types, reconciles scalar-vs-``LIST`` cardinality,
  and infers a repeated element's fields from all occurrences in document order (Issue #75)
- SAX streaming path now produces rich types and participates in ``union_by_name``
  widening, with document-order fragment accumulation and namespace-declaration handling
  (Issues #75, #77, #80)

**Changes**

- ``duckdb-stable-build`` CI matrix bumped to DuckDB v1.5.3; ``duckdb`` submodule →
  ``14eca11bd9``, ``extension-ci-tools`` → ``4b3b37b0`` (Issue #79)

**Compatibility**

- ``duckdb_compat.hpp`` keeps ``duckdb-next-build`` green against DuckDB ``main``
  (per-vector buffer sizing, StructVector/ListVector API changes) (Issue #76)
- MSVC build fix for DuckDB's vendored ``fmt`` (C++17 inline variables)

**Bug Fixes**

- Mixed text/XML document order and prefixed names under ``namespaces:='keep'`` are now
  preserved through the SAX path (Issue #77)

**Internal**

- ``vcpkg.json`` manifest version → 2.1.0

v2.0.1
------

**Bug Fixes**

- Fixed whitespace collapsing in text content — ``read_xml`` collapsed internal
  whitespace (newlines, tabs, multi-space runs) into a single space, destroying
  semantically meaningful structure in CDATA sections, source code, and multi-line
  content (Issue #73)

**New Parameter**

- Added ``preserve_whitespace`` (BOOLEAN, default ``true``) to ``read_xml`` and
  ``read_html``. Default trims leading/trailing whitespace, normalizes CRLF/CR to LF per
  XML 1.0 §2.11, and preserves internal whitespace as-is; ``false`` restores the previous
  collapsing behavior

**Compatibility**

- Added compatibility layer for upcoming DuckDB API breaking changes (bind function
  signature, private ScalarFunction fields, vector header relocations)

**Internal**

- ``vcpkg.json`` manifest version → 2.0.1

v2.0.0
------

**New Features**

- SAX-based streaming parser for very large XML files — files exceeding
  ``maximum_file_size`` are automatically parsed using SAX mode, reducing peak
  memory from ~4x file size (DOM) to proportional to a single record (Issue #68)

  - New ``streaming`` parameter (default: ``true``). When enabled, oversized XML
    files are streamed via libxml2's SAX push parser in 64KB chunks instead of
    building a full DOM tree. Set ``streaming:=false`` to restore the previous
    behavior of erroring on oversized files.
  - SAX mode supports simple tag-name ``record_element`` values (e.g., ``'item'``).
    XPath expressions automatically fall back to DOM parsing.
  - Not available for HTML files (libxml2 HTML parser is DOM-only).

**Changes**

- Reduced default ``maximum_file_size`` from 128MB to 16MB. With SAX streaming
  enabled by default, this threshold now controls when to switch from DOM to SAX
  rather than when to reject files. Files above 16MB are streamed automatically.
  Set ``maximum_file_size`` higher to use DOM for larger files, or set
  ``streaming:=false`` to error on oversized files (previous behavior).

**Limitations**

- SAX mode currently handles flat records (scalars, attributes, repeated elements).
  Nested STRUCT extraction from SAX events is not yet implemented — deeply nested
  records fall back to raw XML string values.

**Testing**

- 68 test suites, 2511 assertions
- Comprehensive DOM/SAX equivalence tests covering type inference, datetime_format,
  record_element, cross-record attribute discovery, large row counts (3000 rows
  across chunk boundaries), UTF-8 content, and nullstr interaction
- Stress tested with 382MB file (1M records): zero data loss, 5x faster than DOM,
  184x less memory (25MB vs 4.6GB peak)

v1.5.0
-----------------

**New Features**

- Added ``datetime_format`` parameter to ``read_xml``, ``read_html``, ``parse_xml``, and
  ``parse_html`` for controlling date/time detection and parsing — supports preset names
  (``auto``, ``none``, ``us``, ``eu``, ``iso``, etc.), custom strftime format strings, and
  lists of formats. Replaces regex-based temporal detection with DuckDB's ``StrpTimeFormat``
  candidate elimination approach (Issue #38)
- Added ``nullstr`` parameter for custom NULL value representation (Issue #40)
- Lazy DOM extraction for reduced peak memory — records are now extracted one at a time
  directly from the DOM instead of caching all rows at once (Issue #17, Phase 1)
- Type inference for elements with attributes — ``#text`` field now infers proper types
  (DOUBLE, INTEGER, DATE, BOOLEAN) instead of defaulting to VARCHAR (Issues #49, #46)

**Improvements**

- Increased default ``maximum_file_size`` from 16MB to 128MB (Issue #66)

**Bug Fixes**

- Fixed ``read_xml`` returning NULL for non-Latin text content — Cyrillic, CJK, and other
  multi-byte UTF-8 characters were being stripped by whitespace trimming (Issue #64)

v1.4.0
------

**New Features**

- Added ``parse_xml(content)`` table function to parse XML strings with schema inference
- Added ``parse_xml_objects(content)`` table function to parse XML strings and return raw XML type
- Added ``parse_html(content)`` table function to parse HTML strings with schema inference
- Added ``parse_html_objects(content)`` table function to parse HTML strings and return raw HTML type

**Bug Fixes**

- Fixed CDATA sections being converted to empty objects in ``xml_to_json`` (Issue #63)

v1.3.3
------

**Bug Fixes**

- Fixed table blocks rendering to HTML (Issue #62)

**Testing**

- Added comprehensive HTML ↔ Duck Block conversion tests

v1.3.2
------

**New Features**

- Added ``filename`` parameter to ``read_xml`` and ``read_html`` functions

**Documentation**

- Fixed high priority documentation issues
- Added documentation badge linking to readthedocs

v1.3.1
------

**Bug Fixes**

- Fixed ``duck_blocks_to_html()`` outputting literal "NULL" for parent elements with NULL content (parent blocks with inline children)

v1.3.0
------

**New Features**

- Added ``html_to_duck_blocks`` function to convert HTML into structured document blocks
- Added ``duck_blocks_to_html`` function to convert document blocks back to HTML
- Added namespace parameter to XPath scalar functions (``xml_extract_text``, ``xml_extract_elements``, etc.)
- Added ``xml_lookup_namespace(prefix)`` to look up common namespace URIs
- Added ``xml_find_undefined_prefixes(xml, xpath)`` to detect undeclared namespace prefixes
- Added implicit casting from XML/HTML types to VARCHAR, enabling string functions on XML/HTML values

**Bug Fixes**

- Fixed UTF-8 encoding in ``html_extract_text`` - characters like "chère" are now correctly preserved (Issue #53)
- Fixed documentation mismatches between README and actual function behavior (Issue #54)
- Added regression tests for ``xml_extract_attributes`` segfault report (Issue #55)

**Documentation**

- Added comprehensive XPath namespace handling documentation with ``local-name()`` examples
- Updated test statistics: 58 test suites, 1901 assertions
- Added documentation for ``html_escape`` and ``html_unescape`` functions
- Created Read the Docs documentation structure

**New Test Coverage**

- Added test suite for namespace handling patterns (Issue #4)
- Added test suite for batch file processing (Issue #17)
- Added tests for UTF-8 encoding with various character sets

v1.2.0
------

**New Features**

- Added ``union_by_name`` parameter for combining files with different schemas
- Added ``all_varchar`` parameter for forcing VARCHAR types
- Added ``force_list`` parameter for ensuring LIST types

**Bug Fixes**

- Fixed cross-record attribute discovery for nested elements (Issue #50)
- Fixed LIST extraction and record element serialization
- Fixed schema consistency for multi-file reads

**Improvements**

- Enhanced thread safety with per-operation configuration (Issue #7)
- Improved error handling for malformed documents

v1.1.0
------

**New Features**

- Added ``read_html`` and ``read_html_objects`` functions
- Added HTML table extraction functions
- Added ``html_extract_links`` and ``html_extract_images``
- Added ``xml_to_json`` with comprehensive options

**Improvements**

- Improved schema inference for complex nested structures
- Better handling of repeated elements
- Enhanced type detection for dates and timestamps

v1.0.0
------

**Initial Release**

- Core XML parsing with libxml2
- ``read_xml`` and ``read_xml_objects`` functions
- XPath extraction functions
- XML validation and formatting utilities
- Basic schema inference
