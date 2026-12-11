File Reading & String Parsing Functions
=======================================

These functions read XML and HTML from files or parse them from strings directly into DuckDB tables.

read_xml
--------

Read XML files with automatic schema inference.

**Syntax:**

.. code-block:: sql

   read_xml(pattern [, options...])

**Parameters:**

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Parameter
     - Type
     - Description
   * - ``pattern``
     - VARCHAR or VARCHAR[]
     - File path, glob pattern, or a list of them (e.g., ``'data.xml'``, ``'*.xml'``)
   * - ``filename``
     - BOOLEAN or VARCHAR
     - ``true`` adds a ``filename`` column after the data columns. A string adds the column under that name (default: false)
   * - ``ignore_errors``
     - BOOLEAN
     - Skip files that fail to parse or are over ``maximum_file_size`` (default: false). A pattern that matches no file is still an error: see ``allow_empty``
   * - ``hive_partitioning``
     - BOOLEAN
     - Add a column for each ``key=value`` directory in the path (default: auto-detected, on when the paths have them)
   * - ``hive_types``, ``hive_types_autocast``
     - STRUCT, BOOLEAN
     - Types of the hive columns, as in ``read_json``
   * - ``allow_empty``
     - BOOLEAN
     - Do not raise for a pattern that matches no file, or for a ``record_element`` that matches no element in any file read for schema inference (default: false). A pattern that matches no file returns no rows. A read with no matching element binds one ``xml XML`` column (``html HTML`` in ``read_html``), plus the ``filename`` column when set. It returns no rows, unless a file past the schema sample has records: those come back whole in that column. When some sampled files match, the schema comes from them as without the flag
   * - ``sample_files``
     - BIGINT
     - How many files schema inference reads, from the first (default: 8). ``-1`` reads every file. Other values below 1 are an error
   * - ``maximum_file_size``
     - BIGINT
     - Maximum file size in bytes for DOM parsing (default: 16MB). Files above this use SAX streaming.
   * - ``record_element``
     - VARCHAR
     - XPath or tag name for elements that become rows
   * - ``root_element``
     - VARCHAR
     - The first element, in document order, whose local name is this value (``prefix:name`` also matches the prefix); its child elements are the rows. DOM and streaming reads agree. A name that matches no element raises an error that names the file.
   * - ``force_list``
     - VARCHAR[]
     - Element names or paths that should always be LIST type (see :ref:`force-list-paths`)
   * - ``auto_detect``
     - BOOLEAN
     - Accepted for compatibility with DuckDB's other readers, and ignored. To skip inference, use ``inference_mode := 'none'``. ``auto_detect := true`` with ``inference_mode := 'none'`` raises a Binder Error
   * - ``max_depth``
     - INTEGER
     - Maximum nesting depth to parse (default: 10)
   * - ``all_varchar``
     - BOOLEAN
     - Force all scalar types to VARCHAR (default: false)
   * - ``auto_type_candidates``
     - VARCHAR[]
     - Scalar types inference may choose, with VARCHAR always allowed (default: every type)
   * - ``union_by_name``
     - BOOLEAN
     - Infer the schema from every file and combine the columns by name (default: false)
   * - ``attr_mode``
     - VARCHAR
     - Attribute handling: 'columns', 'prefixed', 'discard' (default: 'columns')
   * - ``attr_prefix``
     - VARCHAR
     - Prefix for attribute columns when attr_mode='prefixed' (default: '@')
   * - ``text_key``
     - VARCHAR
     - Key for text content in mixed elements (default: '#text')
   * - ``empty_elements``
     - VARCHAR
     - How empty elements type their column: 'null', 'object', 'string' (default: 'null'). See :doc:`../parameters`
   * - ``namespaces``
     - VARCHAR
     - Namespace handling: 'strip', 'expand', 'keep' (default: 'strip')
   * - ``columns``
     - STRUCT
     - Explicit column schema (e.g., ``{name: 'VARCHAR', price: 'DOUBLE'}``)
   * - ``datetime_format``
     - VARCHAR or VARCHAR[]
     - Controls date/time detection. Accepts ``'auto'`` (default), ``'none'``, preset names (``'us'``, ``'eu'``, ``'iso'``), custom strftime strings, or a list of formats.
   * - ``nullstr``
     - VARCHAR or VARCHAR[]
     - String value(s) to interpret as NULL (e.g., ``'N/A'`` or ``['N/A', '-']``)
   * - ``streaming``
     - BOOLEAN
     - Enable SAX streaming for files exceeding ``maximum_file_size`` (default: true). SAX mode only supports simple tag names for ``record_element``. Not available for HTML.
   * - ``schema``, ``column_statistics``
     - MAP
     - From DuckDB's multi-file reader, as in ``read_json``
   * - ``file_row_number``
     - BOOLEAN
     - From DuckDB's multi-file reader. ``true`` is an error (``The file_row_number option is not supported by this reader``), as in ``read_json``

The files are read through DuckDB's multi-file reader, as in ``read_json``. The output has the
inferred columns, then ``filename`` if requested, then one column for each hive key. A query can
also select ``filename`` without the parameter. ``pattern`` also takes a ``VARIANT`` that holds a
path, as in ``read_json``. ``read_html`` takes the same parameters, except ``streaming``.

**Examples:**

.. code-block:: sql

   -- Basic usage
   SELECT * FROM read_xml('catalog.xml');

   -- With glob pattern
   SELECT * FROM read_xml('data/*.xml', filename=true);

   -- Extract specific records
   SELECT * FROM read_xml('feed.xml', record_element := 'item');

   -- Force array type for optional elements
   SELECT * FROM read_xml('products.xml',
       record_element := 'product',
       force_list := ['tag', 'category']
   );

   -- Combine files with different schemas
   SELECT * FROM read_xml('configs/*.xml', union_by_name := true);


read_xml_objects
----------------

Read XML files as raw document objects for custom processing.

**Syntax:**

.. code-block:: sql

   read_xml_objects(pattern [, options...])

**Parameters:**

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Parameter
     - Type
     - Description
   * - ``pattern``
     - VARCHAR or VARCHAR[]
     - File path, glob pattern, or a list of them
   * - ``filename``
     - BOOLEAN or VARCHAR
     - ``true`` adds a ``filename`` column after ``xml``. A string adds the column under that name (default: false)
   * - ``ignore_errors``
     - BOOLEAN
     - Skip files that fail to parse or are over ``maximum_file_size`` (default: false). A pattern that matches no file is still an error: see ``allow_empty``
   * - ``maximum_file_size``
     - BIGINT
     - Maximum file size in bytes (default: 16MB)
   * - ``compression``
     - VARCHAR
     - ``auto`` (default: from the file extension), ``none``, or a codec such as ``gzip``
   * - ``hive_partitioning``
     - BOOLEAN
     - Add a column for each ``key=value`` directory in the path (default: auto-detected, on when the paths have them)
   * - ``hive_types``, ``hive_types_autocast``
     - STRUCT, BOOLEAN
     - Types of the hive columns, as in ``read_json_objects``
   * - ``allow_empty``
     - BOOLEAN
     - Return no rows for a pattern that matches no file, instead of an error (default: false)
   * - ``union_by_name``
     - BOOLEAN
     - Accepted, as in ``read_json_objects``. Every file has the one ``xml`` column

The files are read through DuckDB's multi-file reader, as in ``read_json_objects``.

**Returns:**

A table with column ``xml`` of type ``XML``, one row for each file. Then ``filename`` if
requested, then one column for each hive key. A query can also select ``filename`` without the
parameter.

**Examples:**

.. code-block:: sql

   -- Get raw XML documents
   SELECT xml FROM read_xml_objects('data.xml');

   -- Process with XPath
   SELECT
       filename,
       xml_extract_text(xml, '//title') as title
   FROM read_xml_objects('books/*.xml', filename=true);


read_html
---------

Read HTML files with automatic schema inference.

**Syntax:**

.. code-block:: sql

   read_html(pattern [, options...])

**Parameters:**

Same parameters as ``read_xml``, plus HTML-specific handling.

**Examples:**

.. code-block:: sql

   -- Extract articles from HTML pages
   SELECT * FROM read_html('pages/*.html', record_element := 'article');


read_html_objects
-----------------

Read HTML files as raw document objects.

**Syntax:**

.. code-block:: sql

   read_html_objects(pattern [, options...])

**Parameters:**

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Parameter
     - Type
     - Description
   * - ``pattern``
     - VARCHAR or VARCHAR[]
     - File path, glob pattern, or a list of them
   * - ``filename``
     - BOOLEAN or VARCHAR
     - ``true`` adds a ``filename`` column after ``html``. A string adds the column under that name (default: false)
   * - ``ignore_errors``
     - BOOLEAN
     - Skip files that fail to parse or are over ``maximum_file_size`` (default: false). A pattern that matches no file is still an error: see ``allow_empty``
   * - ``maximum_file_size``
     - BIGINT
     - Maximum file size in bytes (default: 16MB)
   * - ``compression``
     - VARCHAR
     - ``auto`` (default: from the file extension), ``none``, or a codec such as ``gzip``
   * - ``hive_partitioning``
     - BOOLEAN
     - Add a column for each ``key=value`` directory in the path (default: auto-detected, on when the paths have them)
   * - ``hive_types``, ``hive_types_autocast``
     - STRUCT, BOOLEAN
     - Types of the hive columns, as in ``read_json_objects``
   * - ``allow_empty``
     - BOOLEAN
     - Return no rows for a pattern that matches no file, instead of an error (default: false)
   * - ``union_by_name``
     - BOOLEAN
     - Accepted, as in ``read_json_objects``. Every file has the one ``html`` column

The files are read through DuckDB's multi-file reader, as in ``read_json_objects``.

**Returns:**

A table with column ``html`` of type ``HTML``, one row for each file. Then ``filename`` if
requested, then one column for each hive key. A query can also select ``filename`` without the
parameter.

**Examples:**

.. code-block:: sql

   -- Get raw HTML documents
   SELECT html FROM read_html_objects('page.html');

   -- Extract links from multiple pages
   SELECT
       filename,
       html_extract_links(html) as links
   FROM read_html_objects('pages/*.html', filename=true);


String Parsing Functions
------------------------

These functions parse XML and HTML content directly from strings, complementing the file-based ``read_*`` functions.

parse_xml
~~~~~~~~~

Parse XML string with automatic schema inference.

**Syntax:**

.. code-block:: sql

   parse_xml(content [, options...])

**Parameters:**

.. list-table::
   :header-rows: 1
   :widths: 20 15 65

   * - Parameter
     - Type
     - Description
   * - ``content``
     - VARCHAR
     - XML content to parse
   * - ``ignore_errors``
     - BOOLEAN
     - Return empty result instead of error on invalid input (default: false)
   * - ``record_element``
     - VARCHAR
     - XPath or tag name for elements that become rows
   * - ``root_element``
     - VARCHAR
     - The first element, in document order, whose local name is this value (``prefix:name`` also matches the prefix); its child elements are the rows. DOM and streaming reads agree. A name that matches no element raises an error that says the name matched no element in the document.
   * - ``force_list``
     - VARCHAR[]
     - Element names or paths that should always be LIST type (see :ref:`force-list-paths`)
   * - ``auto_detect``
     - BOOLEAN
     - Accepted for compatibility with DuckDB's other readers, and ignored. To skip inference, use ``inference_mode := 'none'``. ``auto_detect := true`` with ``inference_mode := 'none'`` raises a Binder Error
   * - ``max_depth``
     - INTEGER
     - Maximum nesting depth to parse (default: 10)
   * - ``all_varchar``
     - BOOLEAN
     - Force all scalar types to VARCHAR (default: false)
   * - ``auto_type_candidates``
     - VARCHAR[]
     - Scalar types inference may choose, with VARCHAR always allowed (default: every type)
   * - ``columns``
     - STRUCT
     - Explicit column schema (e.g., ``{item: 'INTEGER'}``)

**Examples:**

.. code-block:: sql

   -- Parse XML string with schema inference
   SELECT * FROM parse_xml('<catalog><book><title>DuckDB</title><price>29.99</price></book></catalog>');

   -- Parse multiple records
   SELECT name, value FROM parse_xml(
       '<items><item><name>A</name><value>1</value></item><item><name>B</name><value>2</value></item></items>'
   );

   -- With explicit schema
   SELECT * FROM parse_xml('<root><item>42</item></root>', columns := {item: 'INTEGER'});

   -- Ignore parse errors
   SELECT * FROM parse_xml('<root><item>42</item></root>', ignore_errors := true);


parse_xml_objects
~~~~~~~~~~~~~~~~~

Parse XML string and return as raw XML type.

**Syntax:**

.. code-block:: sql

   parse_xml_objects(content [, ignore_errors=false])

**Returns:**

A table with column ``xml`` of type ``XML``.

**Examples:**

.. code-block:: sql

   -- Parse and validate XML string
   SELECT * FROM parse_xml_objects('<root><item>test</item></root>');

   -- Process with XPath
   SELECT xml_extract_text(xml, '//item') as items
   FROM parse_xml_objects('<root><item>A</item><item>B</item></root>');


parse_html
~~~~~~~~~~

Parse HTML string with automatic schema inference.

**Syntax:**

.. code-block:: sql

   parse_html(content [, options...])

**Parameters:**

Same parameters as ``parse_xml``. HTML parsing is more lenient than XML parsing.

**Examples:**

.. code-block:: sql

   -- Parse HTML content
   SELECT * FROM parse_html('<html><body><div>Content</div></body></html>');

   -- Extract from HTML with record element
   SELECT * FROM parse_html('<ul><li>Item 1</li><li>Item 2</li></ul>', record_element := 'li');


parse_html_objects
~~~~~~~~~~~~~~~~~~

Parse HTML string and return as raw HTML type.

**Syntax:**

.. code-block:: sql

   parse_html_objects(content [, ignore_errors=false])

**Returns:**

A table with column ``html`` of type ``HTML``.

**Examples:**

.. code-block:: sql

   -- Parse HTML string
   SELECT * FROM parse_html_objects('<div><p>Hello World</p></div>');

   -- Process with extraction functions
   SELECT html_extract_text(html) as text
   FROM parse_html_objects('<p>Paragraph <strong>with bold</strong> text.</p>');
