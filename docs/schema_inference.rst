Schema Inference
================

The webbed extension automatically infers DuckDB table schemas from XML and HTML documents using a 3-phase deterministic approach.

Overview
--------

When you read an XML file without specifying a schema, the extension:

1. **Identifies Records** - Determines which XML elements represent table rows
2. **Identifies Columns** - Analyzes child elements and attributes to create columns
3. **Infers Types** - Determines appropriate DuckDB types for each column

Phase 1: Identify Records
-------------------------

By default, immediate children of the root element become rows:

.. code-block:: xml

   <catalog>
     <product>...</product>  <!-- Row 1 -->
     <product>...</product>  <!-- Row 2 -->
     <product>...</product>  <!-- Row 3 -->
   </catalog>

You can customize this with the ``record_element`` parameter:

.. code-block:: sql

   -- Extract nested items as rows
   SELECT * FROM read_xml('feed.xml', record_element := 'item');

   -- Use XPath syntax
   SELECT * FROM read_xml('data.xml', record_element := '//entry');

   -- Select by path
   SELECT * FROM read_xml('data.xml', record_element := 'catalog/products/product');

A ``record_element`` is a tag name, a path of element names, or any other XPath expression:

.. list-table::
   :header-rows: 1
   :widths: 35 65

   * - Value
     - Matches
   * - ``'item'`` or ``'//item'``
     - Every ``item`` element, at any depth
   * - ``'root/item'``, ``'./root/item'`` or ``'/root/item'``
     - ``item`` children of the root element ``root``. A relative path starts at the document, as in XPath.
   * - ``'//parent/item'``
     - ``item`` children of a ``parent`` element, at any depth
   * - Any other XPath, such as ``'//item[@status="active"]'``
     - What libxml2's XPath 1.0 selects, starting at the document

A tag name or a path of element names matches each step by local name, so it finds elements in a
default namespace (``<catalog xmlns="...">``) and ignores a prefix in the document. A path with a
prefixed step, such as ``'/root/a:item'``, is XPath: it matches only elements in the namespace the
document binds ``a`` to on its root element. XPath 1.0 can't name a default namespace, so any other expression only finds such elements
through ``local-name()``, as in ``'//*[local-name()="item"][@status="active"]'``.

A read whose ``record_element`` matches no element in any file read for schema inference raises an
error naming the file's root element, rather than returning an empty table. ``read_xml``,
``read_html``, ``parse_xml`` and ``parse_html`` all raise it. Pass ``columns`` to read a file or
document that may have no records, such as an empty feed, as no rows. ``read_xml`` and ``read_html`` also
take ``allow_empty := true``, which keeps inference for the files that match and binds one opaque
``xml`` (or ``html``) column when no file read for inference matches. That column has no rows,
unless a file past the schema sample has records: those come back whole in it.

.. note::

   A tag name or a path of element names matches the outermost elements it selects. An ``<item>`` inside
   another ``<item>`` is not a row of its own: it stays in its parent's column. Use a path to select
   the inner elements as rows:

   .. code-block:: sql

      SELECT * FROM read_xml('data.xml', record_element := '//attachmentSet/item');

Phase 2: Identify Columns
-------------------------

For each record element, the extension creates columns from:

1. **Attributes** on the record element
2. **Child elements** of the record

.. code-block:: xml

   <product id="123" category="electronics">
     <name>Widget</name>
     <price>29.99</price>
     <tags>
       <tag>new</tag>
       <tag>sale</tag>
     </tags>
   </product>

Results in columns:

- ``id`` (from attribute)
- ``category`` (from attribute)
- ``name`` (from child element)
- ``price`` (from child element)
- ``tags`` (nested STRUCT with LIST)

Repeated Elements
~~~~~~~~~~~~~~~~~

When an element name repeats within a record, it becomes a LIST:

.. code-block:: xml

   <order>
     <item>Product A</item>
     <item>Product B</item>
     <item>Product C</item>
   </order>

The ``item`` column will be ``LIST<VARCHAR>``.

An explicit typed list column also reads an element that wraps its items. With
``columns := {'items': 'INTEGER[]'}``, ``<items><i>1</i><i>2</i></items>`` reads ``[1, 2]``, and
repeated wrappers contribute their items in document order. An element with text of its own
beside its children stays one item. A ``VARCHAR[]`` column keeps a wrapper as its serialized
XML, one item per wrapper.

Use ``force_list`` to ensure array types even for single occurrences:

.. code-block:: sql

   SELECT * FROM read_xml('orders.xml', force_list := ['item']);

.. _force-list-paths:

Forcing nested elements to lists
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Each ``force_list`` entry is an element name or a path of element names separated by ``/``:

.. list-table::
   :header-rows: 1
   :widths: 35 65

   * - Entry
     - Matches
   * - ``'item'`` or ``'//item'``
     - Every ``item`` element, at any depth below the record element
   * - ``'sections/columns'`` or ``'./sections/columns'``
     - ``columns`` elements whose parent is a ``sections`` child of the record element
   * - ``'//columns/items'``
     - ``items`` elements whose parent is a ``columns`` element, at any depth
   * - ``'//Layout/sections'``
     - ``sections`` children of a ``Layout`` element, which may be the record element

A path is relative to the record element, like an XPath child path. It pins one location in
the tree, so an element with the same name elsewhere keeps its inferred type. A step matches
inside every instance of its parent, so a path reaches through a parent that is itself a list.
A forced element that is missing from a record reads as NULL, at the top level and nested alike.

.. code-block:: sql

   -- <Layout><layoutSections><layoutColumns><layoutItems>...</layoutItems></layoutColumns></layoutSections></Layout>
   SELECT * FROM read_xml('layouts.xml',
       record_element := 'Layout',
       force_list := ['layoutSections',
                      'layoutSections/layoutColumns',
                      'layoutSections/layoutColumns/layoutItems']);
   -- layoutSections STRUCT(..., layoutColumns STRUCT(layoutItems STRUCT(...)[])[])[]

XML names can't contain ``/``, so steps need no escaping. A step may hold any other name
character, such as ``.``, ``-``, or non-ASCII letters. Matching is case-sensitive. A namespace-
prefixed step matches the element name as written or by its local name, since element names
keep their prefix in some modes and lose it in others.

Each step must be an XML name. Predicates (``[...]``), attributes (``@``), wildcards (``*``),
axes (``child::``), ``..``, ``//`` within a path, and absolute paths (``/Layout/...``) are
rejected with an error. Empty entries are ignored.

Phase 3: Infer Types
--------------------

The extension automatically detects these types:

.. list-table::
   :header-rows: 1
   :widths: 25 35 40

   * - DuckDB Type
     - Detection Pattern
     - Examples
   * - BOOLEAN
     - true/false, yes/no, on/off
     - ``true``, ``false``, ``yes``, ``no``, ``on``, ``off``
   * - INTEGER/BIGINT
     - Whole numbers, written the way DuckDB prints them
     - ``42``, ``-100``, ``999999``
   * - DOUBLE
     - Decimal numbers in positional notation, whose digits a DOUBLE gives back exactly
     - ``3.14``, ``-0.5``, ``1.0``, ``0.00001``
   * - DATE
     - Date formats (ISO, US, EU)
     - ``2024-01-15``, ``03/15/2024``
   * - TIMESTAMP
     - Date with time
     - ``2024-01-15T10:30:00``
   * - TIMESTAMPTZ
     - Date with time and an offset, ``Z`` or a zone name, alone or mixed with zoneless text (see :ref:`time-zones`)
     - ``2024-01-15T10:30:00+05:00``, ``2024-01-15 10:30:00 America/New_York``
   * - TIME
     - Time of day
     - ``10:30:00``, ``02:30:00 PM``
   * - VARCHAR
     - Everything else
     - ``hello``, ``mixed123``
   * - STRUCT
     - Nested elements
     - ``<address><city>NYC</city></address>``
   * - LIST
     - Repeated elements
     - Multiple ``<tag>`` elements

Temporal type detection uses DuckDB's ``StrpTimeFormat`` with a candidate elimination approach.
A list of format candidates is tested against all sample values; candidates that fail on any
sample are eliminated. The first surviving candidate determines the column type. By default,
auto-detection prioritizes ISO formats, then US, then EU for ambiguous dates.

Elimination runs per column, across every sample. Nested STRUCT fields and repeated (LIST)
elements are typed the same way, but no per-field format is recorded — so when extracting an
*ambiguous* nested value the reader declines rather than guessing. See the note in
:doc:`parameters`.

.. _time-zones:

Time zones
~~~~~~~~~~

A ``TIMESTAMPTZ`` or ``TIMETZ`` value reads the same instant that DuckDB's ``::TIMESTAMPTZ`` and
``::TIMETZ`` casts read from the same text, as ``read_csv`` does. Zone names and the session time
zone come from the ICU extension. Load it with ``LOAD icu`` if your DuckDB build does not load it.

.. code-block:: sql

   SET TimeZone = 'America/Los_Angeles';
   SELECT t FROM read_xml('events.xml', record_element := 'event',
                          columns := {'t': 'TIMESTAMPTZ'});

.. list-table:: A TIMESTAMPTZ column, session zone America/Los_Angeles
   :header-rows: 1
   :widths: 45 55

   * - Text
     - Value
   * - ``2024-01-01 10:00:00``
     - ``2024-01-01 10:00:00-08``: no zone, so the session zone applies
   * - ``2024-01-01 10:00:00+05``
     - ``2023-12-31 21:00:00-08``: the offset fixes the instant
   * - ``2024-01-01 10:00:00 America/New_York``
     - ``2024-01-01 07:00:00-08``
   * - ``2024-07-01 10:00:00 EST``
     - ``2024-07-01 08:00:00-07``: EST is a fixed -05:00 zone
   * - ``2024-01-01 10:00:00 Mars/Olympus``
     - An error, or NULL under ``ignore_errors``

The same rules apply to STRUCT fields, LIST elements, and a ``%Z`` name in ``datetime_format``.
A ``TIMETZ`` value with no offset takes the session zone's offset. A ``TIMESTAMP`` column has no
zone to keep, so a zone name other than ``UTC`` is an error, not dropped.

Without ICU there is no session zone. Text with no zone then reads as UTC, and a zone name is an
error.

Inference types a column as ``TIMESTAMPTZ`` when DuckDB's ``::TIMESTAMPTZ`` cast reads every
sample, as ``read_csv`` does. This covers text with a numeric offset, a zone name or ``Z``, and
zoneless text mixed with any of these. Each value is the instant that the cast gives it, as in the
table above. Text with only a ``UTC`` suffix is ``TIMESTAMP``, as in ``read_csv``. See
:ref:`datetime-format` for the full rule.

Numbers and booleans are detected from the text itself, so the answer has to be a type every
sampled lexeme can be read as. ``0`` and ``1`` are read as integers, not booleans, when they
make up the column; and a column mixing a boolean lexeme with a numeric one has no common
lexical type, so it widens to VARCHAR and keeps both spellings.

A numeric type is chosen only when it can give back the exact text of every sample, because
otherwise the original spelling is lost and no cast can restore it. These stay VARCHAR:

.. list-table::
   :header-rows: 1
   :widths: 40 30 30

   * - Lexeme class
     - Example
     - A numeric type would read
   * - Leading zeros
     - ``007``
     - ``7``
   * - Trailing fractional zeros
     - ``1.10``
     - ``1.1``
   * - Exponent notation
     - ``1e3``
     - ``1000.0``
   * - Sign, hex, digit separator
     - ``+5``, ``0x10``, ``1_000``
     - ``5``, ``16``, ``1000``
   * - Bare decimal point
     - ``.5``, ``5.``
     - ``0.5``, ``5.0``
   * - Negative zero integer
     - ``-0``
     - ``0``
   * - More digits than a DOUBLE holds
     - ``3.14159265358979323846``
     - ``3.141592653589793``

Element text is trimmed before typing, for VARCHAR columns too, so ``<v> 5 </v>`` is the lexeme
``5``. Attribute values keep their whitespace, so ``v=" 5 "`` stays VARCHAR.

A column of integers and decimals still types DOUBLE, so ``1`` and ``2.5`` read as ``1.0`` and
``2.5``. The integer is exact in the double, so ``CAST(v AS BIGINT)`` recovers ``1``. An integer
the double cannot hold exactly, such as ``9007199254740993`` next to ``2.5``, keeps the column
VARCHAR. Under ``union_by_name`` the same holds across files: an integer file beside a decimal
file is DOUBLE when every sampled integer is exact in a double, and VARCHAR otherwise.

The same rule applies to values outside the sample. A value such as ``007`` that reaches an
inferred INTEGER column gets the "does not match column type" error, or NULL under
``ignore_errors``, as any other non-conforming value does (see "Out-of-Sample Values" below).
Types given with ``columns`` are casts the caller asked for and are not checked this way:
``columns := {'v': 'INTEGER'}`` still reads ``007`` as ``7``.

Under ``ignore_errors`` the value reads as NULL with no error. For example, ``0.50`` past the
sample of a DOUBLE column reads as NULL, although DuckDB's cast reads it as ``0.5``.

``numeric_inference := 'lenient'`` turns the rule off. A numeric type is then chosen for any
text DuckDB's cast reads, as in v2.14.1 and earlier: ``1.10`` is DOUBLE ``1.1``, and ``0.50`` past the
sample reads as ``0.5``. Under ``union_by_name``, an integer file beside a decimal file is
DOUBLE. The default is ``'exact'``. Use ``'lenient'`` when the numbers matter and their spelling
does not, such as floats written by another program.

Use the ``datetime_format`` parameter to control this behavior — see :doc:`parameters` for details.

Forcing VARCHAR Types
~~~~~~~~~~~~~~~~~~~~~

Use ``all_varchar`` to prevent type inference issues:

.. code-block:: sql

   -- All scalar values become VARCHAR
   SELECT * FROM read_xml('data.xml', all_varchar := true);

This preserves nested structure (STRUCT, LIST) but converts leaf values:

- ``STRUCT(a INT, b FLOAT)`` → ``STRUCT(a VARCHAR, b VARCHAR)``
- ``LIST<INTEGER>`` → ``LIST<VARCHAR>``

Controlling Depth
-----------------

Limit parsing depth with ``max_depth``:

.. code-block:: sql

   -- Only parse 3 levels deep
   SELECT * FROM read_xml('deep.xml', max_depth := 3);

   -- Unlimited (capped at 10 for safety)
   SELECT * FROM read_xml('deep.xml', max_depth := -1);

.. _inference-mode:

Choosing the Inference Pass
---------------------------

``inference_mode`` sets how bind-time inference reads each file.

* ``'auto'`` (the default) uses DOM inference for a file under ``maximum_file_size``, and streams
  the first ``sample_size`` records of a larger file (see the next section). A file over 16 MiB that
  fits the limit and can seek infers in one streamed pass, as under ``'sax'``. The scan streams a
  file over ``maximum_file_size``, and a file over 16 MiB that can seek, as under ``'sax'``, and reads
  the rest as a tree.
* ``'dom'`` parses the whole file into a tree and infers from every record. A file over
  ``maximum_file_size`` raises the size error instead of streaming a sample.
* ``'sax'`` streams the file, one parse chunk at a time, and keeps only what inference needs per field:
  counts, whether an instance has a child element, an attribute or direct text, attribute names,
  and the sampled values. It infers the same columns and types as ``'dom'``, so a column that first
  appears in the last record is still found. It never holds the whole document, so its memory at
  bind stays bounded on a large file: about 0.1 GB against 3.0 GB for ``'dom'`` on a 200 MB file.
  The scan streams too, one record at a time, as for a file over ``maximum_file_size``, so a full
  read stays bounded as well: 0.1 GB against 3.0 to 5.8 GB for ``'dom'`` on the same file. Two reads
  keep the DOM scan: ``streaming := false``, and a ``MAP`` or ``ARRAY`` column in ``columns``. It
  works with a tag name or a path of element names as ``record_element``; an XPath expression
  raises. ``read_html`` does not support it.
* ``'none'`` infers nothing, and reads no file at bind. One column, ``xml`` of type ``XML``
  (``html`` of type ``HTML`` in ``read_html``), holds each record element whole, with its tag and
  attributes. Query it with ``xml_extract_text`` and the other XPath functions. A
  ``record_element`` that matches nothing gives no rows, because no file is read to check it. To
  get typed columns without inference, pass ``columns``.

Three differences between ``'dom'`` and ``'sax'`` are known. The streamed parse raises libxml2's
limits, and the DOM parse does not. The nesting depth limit goes from 256 elements to 2048. The
10,000,000-byte limits on text, attribute values, CDATA sections, comments and processing
instructions are lifted, as is the 50,000-byte limit on a name. A document past a DOM limit, but
no deeper than 2048 elements, reads under ``'sax'``, or under ``'auto'`` for a file over 16 MiB,
and raises a parse error under ``'dom'``. The streamed scan also returns rows as records
complete, so with a ``LIMIT``, a malformed file whose error comes after its first parse chunk can
return rows under ``'sax'``, or under ``'auto'`` for a file over 16 MiB, where ``'dom'`` raises. A
streamed record may span at most a quarter of ``memory_limit`` (see ``streaming`` in
:doc:`parameters`), so a record larger than that raises under ``'sax'`` and reads under ``'dom'``.

.. code-block:: sql

   -- Find columns in every record of a large file without holding it in memory at bind
   SELECT * FROM read_xml('huge.xml', record_element := 'item', inference_mode := 'sax');

   -- Skip inference: each record element whole, in one XML column
   SELECT xml_extract_text(xml, '/item/name')[1] AS name
   FROM read_xml('huge.xml', record_element := 'item', inference_mode := 'none');

SAX Streaming and Schema Inference
-----------------------------------

When files exceed ``maximum_file_size`` (16MB by default), the extension uses SAX-based
streaming instead of building a full DOM tree. This affects schema inference in two ways:

1. **Sample-based inference** — SAX mode reads the first ``sample_size`` records (default: 10240),
   buffers them to build a synthetic document that the normal inference logic types, then streams
   the rest for extraction. The schema is not revised after the sample window, so columns or types
   that only appear beyond ``sample_size`` records may not be detected. Because the sampled records
   are held in memory, a very large ``sample_size`` raises memory use in SAX mode roughly in
   proportion to the prefix size — the 10240 default is a finite cap chosen to balance detection
   accuracy against that cost.

   The DOM path (files under ``maximum_file_size``) instead applies ``sample_size`` as a cap on the
   number of sampled *values per field*. There, ``sample_size := -1`` samples every value for
   always-correct detection at the cost of scanning the whole input. In SAX mode ``sample_size <= 0``
   triggers a second, memory-bounded pass: after typing from the first 50 records it streams the
   whole file and widens to ``VARCHAR`` any column, or any STRUCT or LIST leaf, whose later values
   do not fit the sampled type (see "Out-of-Sample Values" below). A BOOLEAN column or leaf is not
   widened: a later value that isn't a boolean raises, or reads as NULL under ``ignore_errors``. This is the SAX equivalent of the DOM path's "sample every
   value" — records are tested and discarded per chunk, so detection is complete without buffering
   the whole prefix in memory, at the cost of one extra read of the file.

2. **Tag names and paths of element names only** — SAX mode matches record elements by tag name
   (e.g., ``'item'``) or by a path of element names (e.g., ``'/root/data/item'`` or
   ``'//data/item'``). XPath expressions with predicates, wildcards, axes, or functions, like
   ``'//ns:item[@type="active"]'``, require DOM parsing. When the file is too large for DOM and
   the ``record_element`` needs XPath, the extension raises an error.

.. code-block:: sql

   -- Works in SAX mode (tag name or path)
   SELECT * FROM read_xml('huge.xml', record_element := 'item');
   SELECT * FROM read_xml('huge.xml', record_element := '/root/data/item');

   -- Falls back to DOM (XPath expression)
   SELECT * FROM read_xml('data.xml', record_element := '//item[@status="active"]');

Set ``streaming := false`` to force DOM mode for any file (will error if the file exceeds
``maximum_file_size``).

Inference over Several Files
----------------------------

``read_xml`` and ``read_html`` read files through DuckDB's multi-file reader, as ``read_json``
does. Inference reads the first 8 files of the list and merges their columns in list order. A
column widens to fit every file, and each column keeps its datetime format.

- ``sample_files := n`` reads the first ``n`` files. ``sample_files := -1`` reads every file. Other
  values below 1 are an error.
- ``union_by_name := true`` reads every file.
- A file past the sample is read with the merged schema. A column that only that file has is not
  read.
- When several files fail, the error of the first one in the list is raised.
- ``record_element`` raises an error only when it matches no element in any file read for
  inference. A file without a match then reads as no rows.

The files are inferred in parallel, at most ``xml_inference_threads`` at once (see
:doc:`parameters`).

Out-of-Sample Values
--------------------

Schema inference types each column from a sample of the input, then casts each value of the
columns a query reads to that type during extraction. A value that appears **beyond the sample
window** and does not fit the inferred type, including one the type would rewrite such as ``007``
or ``1.10``, raises an error in a query that reads its column, such as::

   Invalid Input Error: read_xml: value '24 495,40 Kč' does not match column type BIGINT,
   which was inferred from the first N sampled values.

This is most common on **large files**, where the sample necessarily covers only a prefix. Two
ways to handle it:

* ``all_varchar := true`` — skip type inference entirely; every scalar is read as ``VARCHAR`` and
  no value can be rejected. This is the most robust choice for a large file of uncertain or mixed
  data, and it works in both DOM and SAX mode.

  .. code-block:: sql

     SELECT * FROM read_xml('huge.xml', record_element := 'item', all_varchar := true);

* **Widen the detection window** so the sniffer sees the outlier:

  .. code-block:: sql

     -- DOM path (files under maximum_file_size): sample every value, always-correct
     -- detection at the cost of scanning the whole input.
     SELECT * FROM read_xml('data.xml', sample_size := -1);

     -- SAX path (large files): sample_size <= 0 runs a full-file verify pass that widens any
     -- column with an out-of-sample value to VARCHAR, preserving the value. Records are tested
     -- and discarded per chunk, so memory stays O(1) in the file size -- unlike raising
     -- sample_size to a large finite value, which buffers that many records. Costs one extra
     -- read of the file at bind.
     SELECT * FROM read_xml('huge.xml', record_element := 'item', sample_size := -1);

``ignore_errors := true`` is a third option: it replaces each non-conforming value with ``NULL``
and keeps the row, rather than erroring or preserving the original text.

Common Patterns
---------------

RSS Feeds
~~~~~~~~~

.. code-block:: sql

   -- Default: Returns channel metadata
   SELECT * FROM read_xml('feed.rss');

   -- Extract individual items
   SELECT * FROM read_xml('feed.rss', record_element := 'item');

AWS API Responses
~~~~~~~~~~~~~~~~~

.. code-block:: sql

   -- Extract EC2 volumes
   SELECT * FROM read_xml('volumes.xml', record_element := 'item');

Configuration Files
~~~~~~~~~~~~~~~~~~~

.. code-block:: sql

   -- Preserve structure
   SELECT * FROM read_xml('config.xml', unnest_as := 'struct');

   -- Flatten to columns
   SELECT * FROM read_xml('config.xml', unnest_as := 'columns');
