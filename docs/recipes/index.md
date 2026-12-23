# Recipes

Each page solves one task. It has the input, the SQL and the real output. The output is shown with `.mode box`: at the default `duckdb` prompt you also see a row of column types under the header, and the columns are wider.

- [Turn an XML or RSS feed into a typed table](turn-an-xml-feed-into-a-table.md): make one typed row for each record in a feed or export.
- [Read XML files that are too large to load whole](read-large-xml-files.md): stream files that are over the size limit, and find fields that appear late.
- [Fix wrong column types from XML](fix-wrong-column-types.md): set date formats, missing values and column types.
- [Select records in XML that uses namespaces](select-xml-records-under-namespaces.md): pick records and values when the file uses namespaces.
- [Get an HTML table from a page into DuckDB](get-an-html-table-into-duckdb.md): load a `<table>` with the types you want.
- [Extract every matching element from an XML column](extract-elements-from-an-xml-column.md): get every match from XML stored in a column.
- [Write query results as XML](write-query-results-as-xml.md): write a result as one XML document.
