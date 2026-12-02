#pragma once

#include "duckdb.hpp"
#include "xml_parse_error.hpp"
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <libxml/xmlschemas.h>
#include <set>
#include <string>
#include <vector>

namespace duckdb {

// libxml2's limit on open elements without XML_PARSE_HUGE, which webbed leaves off. A deeper document stops the parser
// with XML_ERR_RESOURCE_LIMIT.
static constexpr int32_t LIBXML_MAX_TREE_DEPTH = 256;

// Where the bytes handed to the HTML parser came from, which decides how they are decoded.
enum class HTMLInputEncoding {
	// A VARCHAR or HTML value. DuckDB already holds it as UTF-8, so a <meta charset> in it is stale.
	DECODED_TEXT,
	// Raw file bytes. Decoded per a BOM, then a <meta> charset, then as UTF-8 when valid, else as windows-1252.
	FILE_BYTES
};

// Schema options for XML to JSON conversion
struct XMLToJSONOptions {
	std::vector<std::string> force_list;   // Element names to always convert to arrays
	std::string attr_prefix = "@";         // Prefix for attributes (default "@")
	std::string text_key = "#text";        // Key for text content (default "#text")
	std::string namespaces = "strip";      // Namespace handling: "strip", "expand", "keep" (default "strip")
	std::string xmlns_key = "";            // Key for namespace declarations (default "", empty means disabled)
	std::string empty_elements = "object"; // How to handle empty elements: "object", "null", "string"
};

// Function bind data for XML to JSON with schema
struct XMLToJSONBindData : public FunctionData {
	XMLToJSONOptions options;

	explicit XMLToJSONBindData(XMLToJSONOptions opts) : options(std::move(opts)) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<XMLToJSONBindData>(options);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<XMLToJSONBindData>();
		return options.force_list == other.options.force_list && options.attr_prefix == other.options.attr_prefix &&
		       options.text_key == other.options.text_key && options.namespaces == other.options.namespaces &&
		       options.empty_elements == other.options.empty_elements;
	}
};

// RAII wrapper for libxml2 resources
struct XMLDocRAII {
	xmlDocPtr doc = nullptr;
	xmlXPathContextPtr xpath_ctx = nullptr;
	// True when the parse failed because libxml2 could not allocate memory
	// (XML_ERR_NO_MEMORY), as opposed to the document being malformed. A null doc
	// alone cannot distinguish the two; this captures the difference at parse time.
	bool resource_error = false;

	XMLDocRAII() = default;
	// Take ownership of an already parsed document
	explicit XMLDocRAII(xmlDocPtr adopted);
	// Parses with this thread's reused parser context and shares its dictionary, so the document must be freed on
	// this thread. Keep it function-local. Scan state that outlives a task uses the is_html overload.
	// A non-null failure records the first parse error for ThrowXMLParseError, and url names the input in its report.
	explicit XMLDocRAII(const std::string &xml_str, XMLParseFailure *failure = nullptr, const char *url = nullptr);
	// An HTML parse throws InvalidInputException past a libxml2 resource limit, such as LIBXML_MAX_TREE_DEPTH.
	XMLDocRAII(const std::string &content, bool is_html, HTMLInputEncoding html_input = HTMLInputEncoding::DECODED_TEXT,
	           XMLParseFailure *failure = nullptr, const char *url = nullptr);
	// Parse input pulled through a libxml2 read callback. HTML input is decoded as `html_encoding`.
	XMLDocRAII(xmlInputReadCallback read, void *context, bool is_html, const std::string &html_encoding = "UTF-8",
	           XMLParseFailure *failure = nullptr, const char *url = nullptr);
	~XMLDocRAII();

	// Delete copy operations for safety
	XMLDocRAII(const XMLDocRAII &) = delete;
	XMLDocRAII &operator=(const XMLDocRAII &) = delete;

	// Move operations
	XMLDocRAII(XMLDocRAII &&other) noexcept;
	XMLDocRAII &operator=(XMLDocRAII &&other) noexcept;

	bool IsValid() const {
		return doc != nullptr;
	}

	// True only when parsing failed due to an allocation failure, not malformed input.
	bool HadResourceError() const {
		return resource_error;
	}

	// Register custom namespace prefix-to-URI mappings for XPath evaluation
	void RegisterCustomNamespaces(const case_insensitive_map_t<string> &namespaces);

	// Get all declared namespace prefixes from the document
	case_insensitive_map_t<string> GetDeclaredNamespaces() const;

private:
	void Parse(xmlInputReadCallback read, void *context, bool is_html, const std::string &html_encoding,
	           XMLParseFailure *failure = nullptr, const char *url = nullptr);
};

// Custom deleters for libxml2 resources to use with DuckDB's smart pointers
struct XMLSchemaParserDeleter {
	void operator()(xmlSchemaParserCtxtPtr ptr) const {
		if (ptr)
			xmlSchemaFreeParserCtxt(ptr);
	}
};

struct XMLSchemaDeleter {
	void operator()(xmlSchemaPtr ptr) const {
		if (ptr)
			xmlSchemaFree(ptr);
	}
};

struct XMLSchemaValidDeleter {
	void operator()(xmlSchemaValidCtxtPtr ptr) const {
		if (ptr)
			xmlSchemaFreeValidCtxt(ptr);
	}
};

struct XMLCharDeleter {
	void operator()(xmlChar *ptr) const {
		if (ptr)
			xmlFree(ptr);
	}
};

struct XMLDocDeleter {
	void operator()(xmlDocPtr ptr) const {
		if (ptr)
			xmlFreeDoc(ptr);
	}
};

struct XMLXPathContextDeleter {
	void operator()(xmlXPathContextPtr ptr) const {
		if (ptr)
			xmlXPathFreeContext(ptr);
	}
};

struct XMLXPathObjectDeleter {
	void operator()(xmlXPathObjectPtr ptr) const {
		if (ptr)
			xmlXPathFreeObject(ptr);
	}
};

// Type aliases for DuckDB-style smart pointers
using XMLSchemaParserPtr = std::unique_ptr<xmlSchemaParserCtxt, XMLSchemaParserDeleter>;
using XMLSchemaPtr = std::unique_ptr<xmlSchema, XMLSchemaDeleter>;
using XMLSchemaValidPtr = std::unique_ptr<xmlSchemaValidCtxt, XMLSchemaValidDeleter>;
using XMLCharPtr = std::unique_ptr<xmlChar, XMLCharDeleter>;
using XMLDocPtr = std::unique_ptr<xmlDoc, XMLDocDeleter>;
using XMLXPathContextPtr = std::unique_ptr<xmlXPathContext, XMLXPathContextDeleter>;
using XMLXPathObjectPtr = std::unique_ptr<xmlXPathObject, XMLXPathObjectDeleter>;

// Structure to hold extracted XML element information
struct XMLElement {
	std::string name;
	std::string text_content;
	std::map<std::string, std::string> attributes;
	std::string namespace_uri;
	std::string path;
	int64_t line_number;
};

// Structure for XML comments and CDATA
struct XMLComment {
	std::string content;
	int64_t line_number;
};

// Structure for XML namespaces
struct XMLNamespace {
	std::string prefix;
	std::string uri;
};

// Structure for XML document statistics
struct XMLStats {
	int64_t element_count;
	int64_t attribute_count;
	int64_t max_depth;
	int64_t size_bytes;
	int64_t namespace_count;
};

// Namespace handling modes for XPath functions
enum class NamespaceMode {
	STRICT, // Default: auto-register declared namespaces, raise error on undefined prefix
	IGNORE, // Auto-register declared namespaces, silently fail on undefined prefix (legacy behavior)
	AUTO    // Auto-register declared namespaces + common namespaces + mock undefined prefixes
};

// Configuration for namespace handling in XPath functions
struct NamespaceConfig {
	NamespaceMode mode = NamespaceMode::STRICT;
	case_insensitive_map_t<string> custom_namespaces; // prefix -> uri mappings

	// Check if we have explicit namespace mappings
	bool HasCustomNamespaces() const {
		return !custom_namespaces.empty();
	}
};

// Parse namespaces parameter from various input types
// Accepts: 'strict', 'ignore', 'auto' (strings), MAP(VARCHAR, VARCHAR), LIST<STRUCT>, STRUCT
NamespaceConfig ParseNamespacesParam(const Value &param);

// Detect namespace prefixes used in an XPath expression
// Returns set of prefix strings (excluding XPath axis names like 'child', 'descendant', etc.)
std::set<std::string> DetectXPathPrefixes(const std::string &xpath);

// Transform XPath to use local-name() matching for specified prefixes
// Used when prefixes are undeclared in the document (AUTO mode)
// Example: //gml:pos -> //*[local-name()='pos' and starts-with(name(),'gml:')]
std::string TransformXPathForUndeclaredPrefixes(const std::string &xpath,
                                                const std::set<std::string> &undeclared_prefixes);

// True when the text declares xmlns:prefix, allowing whitespace around the '='
bool DeclaresNamespacePrefix(const std::string &xml_str, const std::string &prefix);

// Inject namespace declarations into an XML document's root element
// Returns modified XML string with xmlns:prefix="uri" declarations added
std::string InjectNamespaceDeclarations(const std::string &xml_str,
                                        const case_insensitive_map_t<string> &namespaces_to_inject);

// Evaluate an XPath expression, raising on a syntactically invalid one (issue #134).
//
// xmlXPathEvalExpression returns NULL for two very different reasons: the expression
// failed to parse, and the expression parsed but could not be evaluated (most commonly
// an undefined namespace prefix). Collapsing both into an empty result makes a typo
// indistinguishable from a query that legitimately matched nothing.
//
// Compiling first separates them. A compile failure is a malformed expression and
// throws InvalidInputException naming the expression. An expression that compiles but
// evaluates to NULL returns nullptr, which callers continue to treat as "no matches" --
// so an undeclared namespace prefix keeps its existing empty result.
//
// Returns the result object, which the caller owns and must xmlXPathFreeObject, or nullptr.
// The result is a node set only when the expression selects nodes. count(//a), sum(...),
// boolean(...) and string(...) yield XPATH_NUMBER, XPATH_BOOLEAN or XPATH_STRING objects with
// no nodesetval.
xmlXPathObjectPtr EvalXPathChecked(xmlXPathContextPtr xpath_ctx, const std::string &xpath);

// EvalXPathChecked for callers that return nodes (elements, fragments, attributes). Throws
// InvalidInputException when the expression yields a number, boolean or string, since those
// callers have no way to represent one.
xmlXPathObjectPtr EvalXPathNodeSet(xmlXPathContextPtr xpath_ctx, const std::string &xpath);

// For a number, boolean or string result, sets `out` to its XPath string value (what
// string() would return: "3", "2.5", "true") and returns true. Returns false for a node set
// or nullptr, which the caller walks node by node.
bool XPathScalarString(xmlXPathObjectPtr obj, std::string &out);

// Detect namespace prefixes used in an XML document (scans for prefix:name patterns)
std::set<std::string> DetectDocumentPrefixes(const std::string &xml_str);

// Get common namespace URI for a well-known prefix (returns empty if not found)
std::string GetCommonNamespaceURI(const std::string &prefix);

// HTML-specific structures
struct HTMLLink {
	std::string text;
	std::string url;
	std::string title;
	int64_t line_number = 0;
};

struct HTMLImage {
	std::string alt_text;
	std::string src;
	std::string title;
	// width/height are meaningful only when the matching has_* flag is set: the attribute was
	// present and parsed as an integer. Otherwise the SQL value is NULL.
	int64_t width = 0;
	int64_t height = 0;
	bool has_width = false;
	bool has_height = false;
	int64_t line_number = 0;
};

struct HTMLTable {
	std::vector<std::string> headers;
	std::vector<std::vector<std::string>> rows;
	// <tfoot> rows, kept apart from body rows so summary rows stay identifiable.
	std::vector<std::vector<std::string>> footers;
	int64_t line_number = 0;
	int64_t num_columns = 0;
	int64_t num_rows = 0;
};

// Outcome of parsing XML content: a valid parse, a malformed document, or a parse that
// failed because libxml2 ran out of memory (distinct so callers can avoid mislabeling a
// transient resource failure as invalid input).
enum class XMLValidity { Valid, Malformed, ResourceError };

// Utility functions
class XMLUtils {
public:
	// Validation functions
	static bool IsValidXML(const std::string &xml_str);
	static bool IsWellFormedXML(const std::string &xml_str);
	// Like IsValidXML but distinguishes an allocation failure from malformed input.
	// A non-null failure records the parse error for ThrowXMLParseError, and url names the input in its report.
	static XMLValidity CheckXML(const std::string &xml_str, XMLParseFailure *failure = nullptr,
	                            const char *url = nullptr);
	static bool ValidateXMLSchema(const std::string &xml_str, const std::string &xsd_schema);
	// Throw InvalidInputException unless `name` is a usable XML element name. Used to prevent markup
	// injection through user-controlled names (to_xml's node_name argument and STRUCT field names),
	// which are otherwise concatenated/emitted into trusted `xml`-typed output unvalidated.
	static void ValidateXMLElementName(const std::string &name);

	// Extraction functions
	static std::vector<XMLElement> ExtractByXPath(const std::string &xml_str, const std::string &xpath);
	static std::vector<XMLElement> ExtractByXPath(const std::string &xml_str, const std::string &xpath,
	                                              const case_insensitive_map_t<string> &namespaces);
	static std::vector<XMLElement> ExtractByXPath(const std::string &xml_str, const std::string &xpath,
	                                              const NamespaceConfig &ns_config);
	static std::string ExtractTextByXPath(const std::string &xml_str, const std::string &xpath);
	static std::string ExtractTextByXPath(const std::string &xml_str, const std::string &xpath,
	                                      const case_insensitive_map_t<string> &namespaces);
	static std::vector<std::string> ExtractAllTextByXPath(const std::string &xml_str, const std::string &xpath);
	static std::vector<std::string> ExtractAllTextByXPath(const std::string &xml_str, const std::string &xpath,
	                                                      const case_insensitive_map_t<string> &namespaces);
	static std::vector<std::string> ExtractAllTextByXPath(const std::string &xml_str, const std::string &xpath,
	                                                      const NamespaceConfig &ns_config);
	//! One result per node matched by `context_xpath`, in document order, holding the text of the
	//! FIRST node that `relative_xpath` matches beneath it. The bool is false when the relative
	//! path matches nothing under that context node.
	//!
	//! WHY THE BOOL, rather than an empty string: absent and present-but-empty are different
	//! documents. `<alter/>` yields {true, ""} and a missing <alter> yields {false, ""}, which the
	//! caller surfaces as '' and NULL respectively.
	//!
	//! The point is POSITIONAL ALIGNMENT. Two ExtractAllTextByXPath calls over sibling paths return
	//! lists of different lengths whenever an element is optional -- `//note/pitch/step` gives four
	//! entries and `//note/pitch/alter` gives two -- so they cannot be zipped and the association
	//! between them is lost. Every call here returns exactly nodeNr entries.
	static std::vector<std::pair<bool, std::string>> ExtractTextByXPathEach(const std::string &xml_str,
	                                                                        const std::string &context_xpath,
	                                                                        const std::string &relative_xpath);
	static std::vector<XMLComment> ExtractComments(const std::string &xml_str);
	static std::vector<XMLComment> ExtractCData(const std::string &xml_str);
	static std::vector<XMLNamespace> ExtractNamespaces(const std::string &xml_str);

	// Content manipulation
	static std::string PrettyPrintXML(const std::string &xml_str);
	static std::string MinifyXML(const std::string &xml_str);
	// HTML's ASCII whitespace: tab, LF, FF, CR and space. A vertical tab is text in HTML.
	static bool IsHTMLWhitespace(char c) {
		return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
	}
	// True for pre, textarea, script and style, whose descendant text keeps its whitespace.
	static bool IsWhitespacePreservingElement(const xmlChar *name);
	// Collapse each whitespace run in the text nodes under `node` to one space, in place, as a browser
	// renders it. Text inside a whitespace-preserving element stays verbatim. `is_space` defines a run.
	static void CollapseTextWhitespace(xmlNodePtr node, bool preserve, bool (*is_space)(char) = IsHTMLWhitespace);

	// Analysis functions
	static XMLStats GetXMLStats(const std::string &xml_str);

	// Conversion functions
	static std::string XMLToJSON(const std::string &xml_str);

	// JSON string escaping, shared so every producer emits the same thing.
	// Handles the full C0 range: unescaped bytes below 0x20 are invalid JSON.
	static std::string EscapeJSONText(const std::string &str);
	static std::string XMLToJSON(const std::string &xml_str, const XMLToJSONOptions &options);
	static std::string JSONToXML(const std::string &json_str);
	static std::string ScalarToXML(const std::string &value, const std::string &node_name);

	// XMLFragment extraction
	static std::string ExtractXMLFragment(const std::string &xml_str, const std::string &xpath);
	static std::string ExtractXMLFragment(const std::string &xml_str, const std::string &xpath,
	                                      const case_insensitive_map_t<string> &namespaces);
	static std::string ExtractXMLFragment(const std::string &xml_str, const std::string &xpath,
	                                      const NamespaceConfig &ns_config);
	static std::string ExtractXMLFragmentAll(const std::string &xml_str, const std::string &xpath);
	static std::string ExtractXMLFragmentAll(const std::string &xml_str, const std::string &xpath,
	                                         const case_insensitive_map_t<string> &namespaces);
	static std::string ExtractXMLFragmentAll(const std::string &xml_str, const std::string &xpath,
	                                         const NamespaceConfig &ns_config);
	static std::vector<std::string> ExtractXMLFragmentList(const std::string &xml_str, const std::string &xpath);
	static std::vector<std::string> ExtractXMLFragmentList(const std::string &xml_str, const std::string &xpath,
	                                                       const case_insensitive_map_t<string> &namespaces);
	static std::vector<std::string> ExtractXMLFragmentList(const std::string &xml_str, const std::string &xpath,
	                                                       const NamespaceConfig &ns_config);

	// Complex type conversion functions for to_xml()
	static void ConvertListToXML(Vector &input_vector, Vector &result, idx_t count, const std::string &node_name);
	static void ConvertStructToXML(Vector &input_vector, Vector &result, idx_t count, const std::string &node_name);

	// Recursive value conversion for nested types - returns xmlNodePtr for direct attachment
	static xmlNodePtr ConvertValueToXMLNode(const Value &value, const LogicalType &type, const std::string &node_name,
	                                        xmlDocPtr doc);

	// HTML-specific extraction functions
	static std::vector<HTMLLink> ExtractHTMLLinks(const std::string &html_str);
	static std::vector<HTMLImage> ExtractHTMLImages(const std::string &html_str);
	static std::vector<HTMLTable> ExtractHTMLTables(const std::string &html_str);
	static std::string ExtractHTMLText(const std::string &html_str, const std::string &selector = "");
	static std::string ExtractHTMLTextByXPath(const std::string &html_str, const std::string &xpath);
	static std::vector<std::string> ExtractHTMLAllTextByXPath(const std::string &html_str, const std::string &xpath);
	// NOTE: Namespace overloads intentionally omitted - HTML5 parsing doesn't support
	// XML namespace declarations. Prefixed elements are treated as literal names.

	// Every HTML parse goes through ParseHTMLDocument. It throws InvalidInputException when the document exceeds a
	// libxml2 resource limit, such as LIBXML_MAX_TREE_DEPTH, because the parser stops there and recovery would
	// silently return the truncated tree. It throws InvalidInputException too when bytes aren't valid in `encoding`,
	// because libxml2 stops decoding there. libxml2 reads UTF-8 without a decoder and replaces a bad byte instead, so a
	// caller passing "UTF-8" validates the bytes itself. It throws OutOfMemoryException when libxml2 cannot allocate.
	// The returned document's encoding is UTF-8 whatever the input's was, so serialising it yields UTF-8.
	static XMLDocPtr ParseHTMLDocument(xmlInputReadCallback read, void *context, const std::string &encoding);
	// FILE_BYTES are decoded per their BOM, <meta> charset or bytes. DECODED_TEXT is a VARCHAR, which DuckDB already
	// holds as UTF-8.
	static XMLDocPtr ParseHTMLDocument(const char *data, idx_t size, HTMLInputEncoding input);
	// The error for bytes that aren't valid in `encoding`.
	static InvalidInputException InvalidHTMLBytes(const std::string &encoding);
	// The encoding that raw HTML file bytes declare with a BOM or a <meta> in `head`, the file's first
	// HTML_ENCODING_HEAD_BYTES. A <meta> must start in the first HTML_ENCODING_SNIFF_BYTES, and is read to its end
	// within `head`, so a label that crosses byte 1024 is read whole. Labels map the way browsers map them. "" when
	// nothing usable is declared.
	static std::string DeclaredHTMLEncoding(const char *head, idx_t head_size);
	static constexpr idx_t HTML_ENCODING_SNIFF_BYTES = 1024;
	static constexpr idx_t HTML_ENCODING_HEAD_BYTES = 2 * HTML_ENCODING_SNIFF_BYTES;

	// HTML entity escaping/unescaping
	static std::string HTMLUnescape(const std::string &html_str);
	static std::string HTMLEscape(const std::string &text);

	// Internal helper functions
	static XMLElement ProcessXMLNode(xmlNodePtr node);
	static std::string GetNodePath(xmlNodePtr node);
	static void InitializeLibXML();
	static void CleanupLibXML();

	// Install libxml2's fail-closed external-entity loader (idempotent, thread-safe).
	// Must run before any parse so that every entry point — including the XSD schema
	// parser, which accepts no XML_PARSE_* flags — refuses external file/network
	// resources (XXE / SSRF hardening). Safe to call from any parse site.
	static void EnsureSecureParsing();
};

} // namespace duckdb
