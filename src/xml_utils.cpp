#include "xml_utils.hpp"
#include "xml_types.hpp"
#include "xml_in_memory_reader.hpp"
#include "html_charset_labels.hpp"
#include "html_encoding_sniffer.hpp"
#include "duckdb_compat.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "yyjson.hpp"
#include <libxml/encoding.h>
#include <libxml/parserInternals.h>
#include <libxml/xmlerror.h>
#include <libxml/xmlschemas.h>
#include <libxml/HTMLparser.h>
#include <libxml/entities.h>
#include <libxml/xpathInternals.h>
#include <libxml/valid.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <iostream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <unordered_set>

namespace duckdb {

using namespace duckdb_yyjson;

// Error suppression is configured per libxml2 context / per parse operation (see the
// XML_PARSE_NOERROR options and the per-context handlers below), never via global state, so
// concurrent parses on different threads don't race. A previous global error handler plus two
// file-static error-state variables (a bool and a std::string) were removed here: they were
// written on every parse but never read, and the shared std::string was a data race under
// parallel execution (heap corruption / intermittent hangs on Windows).

namespace {
// --- XXE / SSRF hardening: fail-closed external entity loader ---------------
// This extension only ever parses XML/HTML/XSD content that is already held in
// memory (string arguments, or files it has itself opened via DuckDB's FileSystem
// and streamed through an in-memory reader). It never legitimately needs libxml2 to
// resolve an *external* resource on its behalf. libxml2 would otherwise open arbitrary
// local files or network URLs referenced from attacker-controlled input via SYSTEM
// external entities, external DTDs, or XSD <xs:import>/<xs:include schemaLocation="...">.
// The schema parser (xmlSchemaNewMemParserCtxt/xmlSchemaParse) accepts no XML_PARSE_*
// flags, so overriding the process-wide external entity loader is the only place these
// schema-side resolutions can be intercepted. Refusing every external URL closes the
// class (arbitrary local file read + SSRF) at all parse sites at once.
xmlExternalEntityLoader g_prev_entity_loader = nullptr;
std::once_flag g_secure_parsing_once;

xmlParserInputPtr SecureNoExternalEntityLoader(const char *URL, const char *ID, xmlParserCtxtPtr ctxt) {
	if (URL != nullptr) {
		// Any external resource (file://, http://, ftp://, absolute or relative path):
		// refuse. Returning nullptr fails the resolution closed — no file is opened and
		// no network request is attempted.
		return nullptr;
	}
	// URL == nullptr means there is no external resource to fetch (e.g. predefined
	// entities); defer to libxml2's prior loader so normal parsing is unaffected.
	if (g_prev_entity_loader) {
		return g_prev_entity_loader(URL, ID, ctxt);
	}
	return nullptr;
}

} // namespace
// A text node from text that may hold NUL bytes. XML 1.0 cannot hold a NUL, even as &#0;, and libxml2 takes a C
// string, so it ended the text at the first NUL. A NUL becomes U+FFFD instead, as in html_escape.
static std::string ReplaceNulForXML(const std::string &text) {
	if (text.find('\0') == std::string::npos) {
		return text;
	}
	std::string result;
	result.reserve(text.size() + 8);
	for (char c : text) {
		if (c == '\0') {
			result += "\xEF\xBF\xBD";
		} else {
			result += c;
		}
	}
	return result;
}

static xmlNodePtr NewXMLTextNode(const std::string &text) {
	return xmlNewText(BAD_CAST ReplaceNulForXML(text).c_str());
}

// Append input to out as JSON string contents. libxml2 returns entity-decoded text, so
// characters illegal raw in a JSON string are re-escaped here. Only ", \ and the C0 control
// range (0x00-0x1F) need escaping per RFC 8259, so runs of other bytes are appended whole.
static void AppendJSONEscaped(std::string &out, const std::string &input) {
	static const char *hex = "0123456789abcdef";
	const char *p = input.data();
	const char *end = p + input.size();
	const char *run = p;
	for (; p < end; p++) {
		auto c = static_cast<unsigned char>(*p);
		if (c >= 0x20 && c != '"' && c != '\\') {
			continue;
		}
		out.append(run, static_cast<size_t>(p - run));
		run = p + 1;
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:
			out += "\\u00";
			out += hex[(c >> 4) & 0xF];
			out += hex[c & 0xF];
			break;
		}
	}
	out.append(run, static_cast<size_t>(end - run));
}

static std::string EscapeJSONString(const std::string &input) {
	std::string out;
	out.reserve(input.size() + 8);
	AppendJSONEscaped(out, input);
	return out;
}

// Silent error handler for schema validation (with varargs to match xmlSchemaValidityErrorFunc)
void XMLSilentSchemaErrorHandler(void *ctx, const char *msg, ...) {
	// Silently ignore schema validation errors without printing to stderr.
	// Registered per-context via xmlSchemaSetParserErrors / xmlSchemaSetValidErrors (no global state).
}

// Forward declarations for namespace handling helpers (defined later in file)
// These are public functions declared in xml_utils.hpp
std::string GetCommonNamespaceURI(const std::string &prefix);
std::set<std::string> DetectDocumentPrefixes(const std::string &xml_str);
std::string InjectNamespaceDeclarations(const std::string &xml_str,
                                        const case_insensitive_map_t<string> &namespaces_to_inject);

// Silent structured error handler for XPath errors (thread-safe, per-context)
// This handler is set on individual XPath contexts to suppress errors like "Undefined namespace prefix"
void XMLSilentXPathErrorHandler(void *ctx, const xmlError *error) {
	// Silently ignore XPath errors without printing to stderr
	// This is thread-safe because it's set per-context, not globally
}

// libxml2 reads an expression as a C string, so a NUL would silently end it there.
static void RejectNulInXPath(const std::string &xpath) {
	if (xpath.find('\0') != std::string::npos) {
		throw InvalidInputException("XPath expression contains a NUL byte");
	}
}

// See xml_utils.hpp for why this compiles before evaluating.
xmlXPathObjectPtr EvalXPathChecked(xmlXPathContextPtr xpath_ctx, const std::string &xpath) {
	if (!xpath_ctx) {
		return nullptr;
	}
	RejectNulInXPath(xpath);
	xmlXPathCompExprPtr compiled = xmlXPathCtxtCompile(xpath_ctx, BAD_CAST xpath.c_str());
	if (!compiled) {
		throw InvalidInputException("Invalid XPath expression: '%s'", xpath);
	}
	xmlResetError(&xpath_ctx->lastError);
	xmlXPathObjectPtr result = xmlXPathCompiledEval(compiled, xpath_ctx);
	xmlXPathFreeCompExpr(compiled);
	// libxml2 reports a node set past its 10 million node cap the same way as a failed allocation. Other evaluation
	// errors, such as an undefined namespace prefix, still read as no match.
	if (!result && xpath_ctx->lastError.code == XML_ERR_NO_MEMORY) {
		throw OutOfMemoryException("XPath expression '%s' ran out of memory or selects more nodes than libxml2 allows "
		                           "(10 million). Use a narrower path, or a simple record_element name.",
		                           xpath);
	}
	return result;
}

xmlXPathObjectPtr EvalXPathNodeSet(xmlXPathContextPtr xpath_ctx, const std::string &xpath) {
	xmlXPathObjectPtr result = EvalXPathChecked(xpath_ctx, xpath);
	if (result && result->type != XPATH_NODESET) {
		const char *kind = result->type == XPATH_NUMBER    ? "a number"
		                   : result->type == XPATH_BOOLEAN ? "a boolean"
		                   : result->type == XPATH_STRING  ? "a string"
		                                                   : "a value that is not a node set";
		xmlXPathFreeObject(result);
		throw InvalidInputException("XPath expression '%s' evaluates to %s. This function needs an expression that "
		                            "selects nodes. Use xml_extract_text to get the value.",
		                            xpath, kind);
	}
	return result;
}

bool XPathScalarString(xmlXPathObjectPtr obj, std::string &out) {
	if (!obj || (obj->type != XPATH_NUMBER && obj->type != XPATH_BOOLEAN && obj->type != XPATH_STRING)) {
		return false;
	}
	XMLCharPtr str(xmlXPathCastToString(obj));
	out = str ? std::string(reinterpret_cast<const char *>(str.get())) : std::string();
	return true;
}

// Helper function to register all namespace declarations from the document into the XPath context.
// This enables XPath expressions like "//gml:posList" to work when xmlns:gml="..." is declared.
// Without this, libxml2's XPath engine requires manual registration of each namespace prefix.
// See: https://grantm.github.io/perl-libxml-by-example/namespaces.html
static void RegisterDocumentNamespaces(xmlDocPtr doc, xmlXPathContextPtr xpath_ctx) {
	if (!doc || !xpath_ctx) {
		return;
	}

	xmlNodePtr root = xmlDocGetRootElement(doc);
	if (!root) {
		return;
	}

	// Get all in-scope namespaces for the root element
	xmlNsPtr *nsList = xmlGetNsList(doc, root);
	if (nsList) {
		// Register each namespace with a prefix
		for (int i = 0; nsList[i] != NULL; i++) {
			xmlNsPtr ns = nsList[i];
			// Only register namespaces that have a prefix (skip default namespace)
			// Default namespace (prefix=NULL) cannot be used in XPath 1.0 expressions directly
			if (ns->prefix && ns->href) {
				xmlXPathRegisterNs(xpath_ctx, ns->prefix, ns->href);
			}
		}
		// Free the array (but not the namespace structures themselves, they belong to the document)
		xmlFree(nsList);
	}

	// A prefix declared only below the root is registered too. The first declaration in document order wins.
	for (xmlNodePtr node = root->children; node && node != root;) {
		if (node->type == XML_ELEMENT_NODE) {
			for (xmlNsPtr ns = node->nsDef; ns; ns = ns->next) {
				if (ns->prefix && ns->href && !xmlXPathNsLookup(xpath_ctx, ns->prefix)) {
					xmlXPathRegisterNs(xpath_ctx, ns->prefix, ns->href);
				}
			}
			if (node->children) {
				node = node->children;
				continue;
			}
		}
		while (node != root && !node->next) {
			node = node->parent;
		}
		if (node != root) {
			node = node->next;
		}
	}
}

// A silent, per-context error handler keeps XPath errors off the global handler.
static xmlXPathContextPtr NewDocumentXPathContext(xmlDocPtr doc) {
	if (!doc) {
		return nullptr;
	}
	xmlXPathContextPtr xpath_ctx = xmlXPathNewContext(doc);
	if (xpath_ctx) {
		xmlXPathSetErrorHandler(xpath_ctx, XMLSilentXPathErrorHandler, nullptr);
		RegisterDocumentNamespaces(doc, xpath_ctx);
	}
	return xpath_ctx;
}

XMLDocRAII::XMLDocRAII(xmlDocPtr adopted) : doc(adopted) {
	xpath_ctx = NewDocumentXPathContext(doc);
}

// libxml2 changes every dictionary reference count under one process-wide mutex, and a fresh parser
// context creates and frees its own dictionary. Reusing one context per thread drops those per-parse
// locks. Its documents share its dictionary, so they must be freed on the thread that parsed them.
struct ThreadParserContext {
	static constexpr size_t MAX_DICT_ENTRIES = 1 << 16;
	xmlParserCtxtPtr ctxt = nullptr;
	bool build_tree;

	explicit ThreadParserContext(bool build_tree) : build_tree(build_tree) {
	}

	~ThreadParserContext() {
		Discard();
	}
	xmlParserCtxtPtr Acquire() {
		if (ctxt && xmlDictSize(xmlCtxtGetDict(ctxt)) > MAX_DICT_ENTRIES) {
			Discard();
		}
		if (!ctxt) {
			ctxt = build_tree ? xmlNewParserCtxt() : NewCheckOnlyContext();
		}
		return ctxt;
	}
	// Keeps the document and DTD callbacks, so declared entities still resolve, and drops the ones that build
	// element, text, and comment nodes. Well-formedness checks run in the parser regardless of callbacks.
	static xmlParserCtxtPtr NewCheckOnlyContext() {
		xmlSAXHandler sax;
		xmlSAXVersion(&sax, 2);
		sax.startElementNs = nullptr;
		sax.endElementNs = nullptr;
		sax.startElement = nullptr;
		sax.endElement = nullptr;
		sax.characters = nullptr;
		sax.ignorableWhitespace = nullptr;
		sax.cdataBlock = nullptr;
		sax.comment = nullptr;
		sax.processingInstruction = nullptr;
		sax.reference = nullptr;
		return xmlNewSAXParserCtxt(&sax, nullptr);
	}
	void Discard() {
		if (ctxt) {
			xmlFreeParserCtxt(ctxt);
			ctxt = nullptr;
		}
	}
};

static thread_local ThreadParserContext thread_parser_context(true);
static thread_local ThreadParserContext thread_check_context(false);

XMLDocRAII::XMLDocRAII(const std::string &xml_str, XMLParseFailure *failure, const char *url) {
	// Parse the XML with options to suppress error messages (thread-safe, per-operation config)
	// XML_PARSE_NOERROR: suppress error reports to stderr
	// XML_PARSE_NOWARNING: suppress warning reports to stderr
	// XML_PARSE_NONET: forbid network access. We deliberately do NOT set XML_PARSE_NOENT,
	//   XML_PARSE_DTDLOAD or XML_PARSE_DTDVALID, so external entities are never substituted or
	//   fetched. The fail-closed entity loader (EnsureSecureParsing) is the primary XXE defense;
	//   NONET is belt-and-suspenders for the network case.
	// Note: We intentionally DO NOT use XML_PARSE_RECOVER to maintain strict parsing behavior
	XMLUtils::EnsureSecureParsing();
	xmlParserCtxtPtr parser_ctx = thread_parser_context.Acquire();
	if (parser_ctx) {
		XMLInMemoryReader reader {xml_str.data(), xml_str.size(), 0};
		int options = XML_PARSE_NOWARNING | XML_PARSE_NONET;
		if (failure) {
			xmlCtxtSetErrorHandler(parser_ctx, XMLCaptureFirstError, failure);
			// xmlCtxtReadIO can only add NOERROR, which an earlier parse on this reused context may have set.
			xmlCtxtSetOptions(parser_ctx, options);
		} else {
			options |= XML_PARSE_NOERROR;
		}
		doc = xmlCtxtReadIO(parser_ctx, XMLInMemoryReaderRead, XMLInMemoryReaderClose, &reader, url, nullptr, options);

		// Check if parsing failed (NULL doc means fatal error)
		if (failure) {
			if (!doc) {
				failure->CaptureLastError(parser_ctx);
			}
			xmlCtxtSetErrorHandler(parser_ctx, nullptr, nullptr);
		}
		if (!doc) {
			// Capture whether the failure was an allocation failure rather than malformed input.
			const xmlError *last_error = xmlCtxtGetLastError(parser_ctx);
			if (last_error && last_error->code == XML_ERR_NO_MEMORY) {
				resource_error = true;
				thread_parser_context.Discard();
			}
		}
	} else {
		// The parser context itself could not be allocated, which only happens when
		// libxml2 is out of memory. Treat it as a resource failure, not malformed input.
		resource_error = true;
	}

	xpath_ctx = NewDocumentXPathContext(doc);
}

// The HTML parse is given no URL, so set it afterwards: errors name the file from it, as for XML.
static void SetDocumentURL(xmlDocPtr doc, const char *url) {
	if (doc && url && !doc->URL) {
		doc->URL = xmlStrdup(BAD_CAST url);
	}
}

XMLDocRAII::XMLDocRAII(const std::string &content, bool is_html, HTMLInputEncoding html_input, XMLParseFailure *failure,
                       const char *url) {
	if (is_html) {
		doc = XMLUtils::ParseHTMLDocument(content.data(), content.size(), html_input).release();
		SetDocumentURL(doc, url);
		xpath_ctx = NewDocumentXPathContext(doc);
		return;
	}
	XMLInMemoryReader reader {content.data(), content.size(), 0};
	Parse(XMLInMemoryReaderRead, &reader, false, std::string(), failure, url);
}

XMLDocRAII::XMLDocRAII(xmlInputReadCallback read, void *context, bool is_html, const std::string &html_encoding,
                       XMLParseFailure *failure, const char *url) {
	Parse(read, context, is_html, html_encoding, failure, url);
}

struct HTMLParserCtxtDeleter {
	void operator()(htmlParserCtxtPtr ptr) const {
		if (ptr)
			htmlFreeParserCtxt(ptr);
	}
};

// A decoder error fails libxml2's input buffer. The parse ends there and RECOVER returns the tree so far. Later errors
// can replace it as the last error, and a handler on the context records it when it happens.
static void RecordHTMLDecodeError(void *data, const xmlError *error) {
	if (error && error->domain == XML_FROM_IO && error->code == XML_ERR_INVALID_ENCODING) {
		*static_cast<bool *>(data) = true;
	}
}

XMLDocPtr XMLUtils::ParseHTMLDocument(xmlInputReadCallback read, void *context, const std::string &encoding) {
	EnsureSecureParsing();
	std::unique_ptr<htmlParserCtxt, HTMLParserCtxtDeleter> ctxt(htmlNewParserCtxt());
	if (!ctxt) {
		throw OutOfMemoryException("libxml2 could not allocate an HTML parser context");
	}
	bool decode_failed = false;
	xmlCtxtSetErrorHandler(ctxt.get(), RecordHTMLDecodeError, &decode_failed);
	// RECOVER keeps malformed HTML parsing. HUGE stays off, so LIBXML_MAX_TREE_DEPTH and libxml2's other limits hold.
	// Errors go to the context's handler, which prints nothing.
	XMLDocPtr doc(htmlCtxtReadIO(ctxt.get(), read, XMLInMemoryReaderClose, context, nullptr, encoding.c_str(),
	                             HTML_PARSE_RECOVER | HTML_PARSE_NOWARNING | HTML_PARSE_NONET));
	// A resource limit stops the parser, so no later error replaces it as the context's last error.
	const xmlError *error = xmlCtxtGetLastError(ctxt.get());
	if (error && error->code == XML_ERR_NO_MEMORY) {
		throw OutOfMemoryException("libxml2 ran out of memory parsing an HTML document");
	}
	if (error && error->code == XML_ERR_RESOURCE_LIMIT) {
		std::string detail = error->message ? StringUtil::Replace(error->message, "\n", "") : "";
		if (StringUtil::Contains(detail, "depth")) {
			throw InvalidInputException("HTML document nests elements deeper than libxml2's limit of %d levels",
			                            LIBXML_MAX_TREE_DEPTH);
		}
		// libxml2 refuses to grow its input buffer past XML_MAX_LOOKUP_LIMIT bytes for one token.
		if (StringUtil::Contains(detail, "XML_PARSE_HUGE")) {
			throw InvalidInputException(
			    "HTML document has a text node, attribute value, comment or tag longer than libxml2's limit of %d "
			    "bytes",
			    XML_MAX_LOOKUP_LIMIT);
		}
		throw InvalidInputException("HTML document exceeds a libxml2 parser limit: %s", detail);
	}
	// UTF-8 input reports a bad byte per character and parses on with U+FFFD in its place, as a browser does.
	if (decode_failed && encoding != "UTF-8") {
		throw InvalidHTMLBytes(encoding);
	}
	if (doc) {
		// libxml2 decoded the input to UTF-8. Recording that keeps a later dump from re-encoding to the source charset.
		if (doc->encoding) {
			xmlFree(const_cast<xmlChar *>(doc->encoding));
		}
		doc->encoding = xmlStrdup(BAD_CAST "UTF-8");
	}
	return doc;
}

InvalidInputException XMLUtils::InvalidHTMLBytes(const std::string &encoding) {
	return InvalidInputException("HTML document has bytes that aren't valid %s, where libxml2 stopped decoding it",
	                             encoding);
}

XMLDocPtr XMLUtils::ParseHTMLDocument(const char *data, idx_t size, HTMLInputEncoding input) {
	std::string encoding = "UTF-8";
	if (input == HTMLInputEncoding::FILE_BYTES) {
		encoding = DeclaredHTMLEncoding(data, MinValue<idx_t>(size, HTML_ENCODING_HEAD_BYTES));
		if (encoding.empty()) {
			UndeclaredEncodingSniffer sniffer;
			sniffer.Feed(data, size);
			encoding = sniffer.Encoding();
		}
	}
	XMLInMemoryReader reader {data, NumericCast<size_t>(size), 0};
	return ParseHTMLDocument(XMLInMemoryReaderRead, &reader, encoding);
}

static bool IsHTMLSpace(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

// The charset parameter of an http-equiv content value, as in "text/html; charset=iso-8859-1", or "".
static std::string ContentCharset(const std::string &content) {
	size_t pos = 0;
	while ((pos = content.find("charset", pos)) != std::string::npos) {
		size_t i = pos + 7;
		while (i < content.size() && IsHTMLSpace(content[i])) {
			i++;
		}
		if (i >= content.size() || content[i] != '=') {
			pos = i;
			continue;
		}
		i++;
		while (i < content.size() && IsHTMLSpace(content[i])) {
			i++;
		}
		if (i < content.size() && (content[i] == '"' || content[i] == '\'')) {
			auto end = content.find(content[i], i + 1);
			return end == std::string::npos ? "" : content.substr(i + 1, end - i - 1);
		}
		size_t start = i;
		while (i < content.size() && !IsHTMLSpace(content[i]) && content[i] != ';') {
			i++;
		}
		return content.substr(start, i - start);
	}
	return "";
}

// Reads the attribute at `i` in a lowercased tag, as the HTML standard's prescan gets an attribute, and leaves `i` past
// it. Returns false at the tag's closing '>' or the end of `s`, with `i` on that '>'.
static bool NextPrescanAttribute(const std::string &s, size_t &i, std::string &name, std::string &value) {
	while (i < s.size() && (IsHTMLSpace(s[i]) || s[i] == '/')) {
		i++;
	}
	if (i >= s.size() || s[i] == '>') {
		return false;
	}
	size_t name_start = i;
	while (i < s.size() && !IsHTMLSpace(s[i]) && s[i] != '=' && s[i] != '>' && s[i] != '/') {
		i++;
	}
	name = s.substr(name_start, i - name_start);
	value.clear();
	while (i < s.size() && IsHTMLSpace(s[i])) {
		i++;
	}
	if (i >= s.size() || s[i] != '=') {
		return true;
	}
	i++;
	while (i < s.size() && IsHTMLSpace(s[i])) {
		i++;
	}
	if (i < s.size() && (s[i] == '"' || s[i] == '\'')) {
		auto end = s.find(s[i], i + 1);
		if (end == std::string::npos) {
			end = s.size();
		}
		value = s.substr(i + 1, end - i - 1);
		i = MinValue<size_t>(end + 1, s.size());
	} else {
		size_t value_start = i;
		while (i < s.size() && !IsHTMLSpace(s[i]) && s[i] != '>') {
			i++;
		}
		value = s.substr(value_start, i - value_start);
	}
	return true;
}

static bool IsASCIIAlpha(char c) {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// The encoding the first usable <meta> in `head` declares, through a charset attribute or an http-equiv content-type
// content, or "". It follows the prescan in the HTML standard: comments are skipped, every tag's attributes are parsed
// so a quoted value can't hide or fake a <meta>, and a <meta> naming an encoding libxml2 can't decode is passed over
// for a later one. Only a tag that starts in the first HTML_ENCODING_SNIFF_BYTES counts, but it is read past them.
static std::string FindMetaCharset(const char *head, idx_t size) {
	std::string lower(head, size);
	std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
	const size_t start_limit = MinValue<idx_t>(size, XMLUtils::HTML_ENCODING_SNIFF_BYTES);
	size_t pos = 0;
	std::string name;
	std::string value;
	while ((pos = lower.find('<', pos)) != std::string::npos && pos < start_limit) {
		if (lower.compare(pos, 4, "<!--") == 0) {
			auto end = lower.find("-->", pos + 4);
			if (end == std::string::npos) {
				return "";
			}
			pos = end + 3;
			continue;
		}
		if (lower.compare(pos, 5, "<meta") == 0 && pos + 5 < lower.size() &&
		    (IsHTMLSpace(lower[pos + 5]) || lower[pos + 5] == '/')) {
			size_t i = pos + 5;
			std::string charset;
			std::string content;
			bool content_type = false;
			while (NextPrescanAttribute(lower, i, name, value)) {
				if (name == "charset" && charset.empty()) {
					charset = value;
				} else if (name == "content" && content.empty()) {
					content = value;
				} else if (name == "http-equiv" && value == "content-type") {
					content_type = true;
				}
			}
			auto label = !charset.empty() ? charset : content_type ? ContentCharset(content) : "";
			auto encoding = HTMLDecoderForLabel(label);
			if (!encoding.empty()) {
				return encoding;
			}
			pos = i;
			continue;
		}
		size_t name_at = pos + (pos + 1 < lower.size() && lower[pos + 1] == '/' ? 2 : 1);
		if (name_at < lower.size() && IsASCIIAlpha(lower[name_at])) {
			// Another tag. Its attributes are skipped whole, so a '<' inside a quoted value starts nothing.
			size_t i = name_at;
			while (i < lower.size() && !IsHTMLSpace(lower[i]) && lower[i] != '>') {
				i++;
			}
			while (NextPrescanAttribute(lower, i, name, value)) {
			}
			pos = i;
			continue;
		}
		if (pos + 1 < lower.size() && (lower[pos + 1] == '!' || lower[pos + 1] == '/' || lower[pos + 1] == '?')) {
			auto end = lower.find('>', pos + 1);
			if (end == std::string::npos) {
				return "";
			}
			pos = end + 1;
			continue;
		}
		pos++;
	}
	return "";
}

std::string XMLUtils::DeclaredHTMLEncoding(const char *head, idx_t head_size) {
	auto bytes = reinterpret_cast<const unsigned char *>(head);
	if (head_size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
		return "UTF-8";
	}
	if (head_size >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
		return "UTF-16LE";
	}
	if (head_size >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
		return "UTF-16BE";
	}
	return FindMetaCharset(head, head_size);
}

void XMLDocRAII::Parse(xmlInputReadCallback read, void *context, bool is_html, const std::string &html_encoding,
                       XMLParseFailure *failure, const char *url) {
	XMLUtils::EnsureSecureParsing();

	if (is_html) {
		doc = XMLUtils::ParseHTMLDocument(read, context, html_encoding).release();
		SetDocumentURL(doc, url);
	} else {
		// Parse as XML with error message suppression (thread-safe, per-operation config)
		// Do NOT use RECOVER flag to maintain strict XML parsing behavior
		xmlParserCtxtPtr parser_ctx = xmlNewParserCtxt();
		if (parser_ctx) {
			int options = XML_PARSE_NOWARNING | XML_PARSE_NONET;
			if (failure) {
				xmlCtxtSetErrorHandler(parser_ctx, XMLCaptureFirstError, failure);
			} else {
				options |= XML_PARSE_NOERROR;
			}
			doc = xmlCtxtReadIO(parser_ctx, read, XMLInMemoryReaderClose, context, url, nullptr, options);
			if (!doc) {
				if (failure) {
					failure->CaptureLastError(parser_ctx);
				}
				// Distinguish an allocation failure from malformed input before freeing
				// the context (the error object is owned by the parser context).
				const xmlError *last_error = xmlCtxtGetLastError(parser_ctx);
				if (last_error && last_error->code == XML_ERR_NO_MEMORY) {
					resource_error = true;
				}
			}
			xmlFreeParserCtxt(parser_ctx);
		} else {
			// The parser context itself could not be allocated, which only happens when
			// libxml2 is out of memory. Treat it as a resource failure, not malformed input.
			resource_error = true;
		}
	}

	xpath_ctx = NewDocumentXPathContext(doc);
}

XMLDocRAII::~XMLDocRAII() {
	if (xpath_ctx) {
		// The per-context XPath error handler is released with the context; no global reset needed.
		xmlXPathFreeContext(xpath_ctx);
		xpath_ctx = nullptr;
	}
	if (doc) {
		xmlFreeDoc(doc);
		doc = nullptr;
	}
}

XMLDocRAII::XMLDocRAII(XMLDocRAII &&other) noexcept
    : doc(other.doc), xpath_ctx(other.xpath_ctx), resource_error(other.resource_error) {
	other.doc = nullptr;
	other.xpath_ctx = nullptr;
}

XMLDocRAII &XMLDocRAII::operator=(XMLDocRAII &&other) noexcept {
	if (this != &other) {
		// Clean up current resources
		if (xpath_ctx)
			xmlXPathFreeContext(xpath_ctx);
		if (doc)
			xmlFreeDoc(doc);

		// Move from other
		doc = other.doc;
		xpath_ctx = other.xpath_ctx;
		resource_error = other.resource_error;
		other.doc = nullptr;
		other.xpath_ctx = nullptr;
	}
	return *this;
}

void XMLDocRAII::RegisterCustomNamespaces(const case_insensitive_map_t<string> &namespaces) {
	if (!xpath_ctx) {
		return;
	}
	for (const auto &ns_pair : namespaces) {
		xmlXPathRegisterNs(xpath_ctx, BAD_CAST ns_pair.first.c_str(), BAD_CAST ns_pair.second.c_str());
	}
}

case_insensitive_map_t<string> XMLDocRAII::GetDeclaredNamespaces() const {
	case_insensitive_map_t<string> result;
	if (!doc) {
		return result;
	}

	xmlNodePtr root = xmlDocGetRootElement(doc);
	if (!root) {
		return result;
	}

	// Get all in-scope namespaces for the root element
	xmlNsPtr *nsList = xmlGetNsList(doc, root);
	if (!nsList) {
		return result;
	}

	// Collect all namespaces with prefixes
	for (int i = 0; nsList[i] != NULL; i++) {
		xmlNsPtr ns = nsList[i];
		if (ns->prefix && ns->href) {
			result[std::string((const char *)ns->prefix)] = std::string((const char *)ns->href);
		}
	}

	xmlFree(nsList);
	return result;
}

void XMLUtils::EnsureSecureParsing() {
	std::call_once(g_secure_parsing_once, []() {
		xmlInitParser();
		g_prev_entity_loader = xmlGetExternalEntityLoader();
		xmlSetExternalEntityLoader(SecureNoExternalEntityLoader);
	});
}

void XMLUtils::InitializeLibXML() {
	xmlInitParser();
	LIBXML_TEST_VERSION;
	// Install the fail-closed entity loader at extension load. A call_once guard at every
	// parse site (below) is the belt-and-suspenders backstop in case any code path parses
	// before Load() runs.
	EnsureSecureParsing();
}

void XMLUtils::CleanupLibXML() {
	xmlCleanupParser();
}

bool XMLUtils::IsValidXML(const std::string &xml_str) {
	// A well-formed document has a root element, so it contains `<`. That is byte 0x3C in every
	// encoding libxml2 detects without a declaration except EBCDIC, which it detects only from the
	// leading bytes 4C 6F A7 94. Rejecting other strings without a '<' byte skips a parse (and its
	// error formatting) for the plain values to_xml checks per field.
	if (!memchr(xml_str.data(), '<', xml_str.size())) {
		static const char ebcdic_decl[] = {'\x4C', '\x6F', '\xA7', '\x94'};
		bool maybe_ebcdic = xml_str.size() >= 4 && memcmp(xml_str.data(), ebcdic_decl, 4) == 0;
		if (!maybe_ebcdic) {
			return false;
		}
	}
	XMLUtils::EnsureSecureParsing();
	xmlParserCtxtPtr parser_ctx = thread_check_context.Acquire();
	if (!parser_ctx) {
		return false;
	}
	XMLInMemoryReader reader {xml_str.data(), xml_str.size(), 0};
	xmlDocPtr checked = xmlCtxtReadIO(parser_ctx, XMLInMemoryReaderRead, XMLInMemoryReaderClose, &reader, nullptr,
	                                  nullptr, XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
	if (!checked) {
		const xmlError *last_error = xmlCtxtGetLastError(parser_ctx);
		if (last_error && last_error->code == XML_ERR_NO_MEMORY) {
			thread_check_context.Discard();
		}
		return false;
	}
	xmlFreeDoc(checked);
	return true;
}

bool XMLUtils::IsWellFormedXML(const std::string &xml_str) {
	return IsValidXML(xml_str);
}

XMLValidity XMLUtils::CheckXML(const std::string &xml_str, XMLParseFailure *failure, const char *url) {
	XMLDocRAII xml_doc(xml_str, failure, url);
	if (xml_doc.IsValid()) {
		return XMLValidity::Valid;
	}
	// A failed parse is either malformed input or an allocation failure under memory
	// pressure; the latter must not be reported as invalid input.
	return xml_doc.HadResourceError() ? XMLValidity::ResourceError : XMLValidity::Malformed;
}

std::string XMLUtils::GetNodePath(xmlNodePtr node) {
	if (!node)
		return "";

	std::vector<std::string> path_parts;
	xmlNodePtr current = node;

	while (current && current->type == XML_ELEMENT_NODE) {
		if (current->name) {
			path_parts.insert(path_parts.begin(), std::string((const char *)current->name));
		}
		current = current->parent;
	}

	std::string path = "/";
	for (const auto &part : path_parts) {
		path += part + "/";
	}
	return path.substr(0, path.length() - 1); // Remove trailing slash
}

XMLElement XMLUtils::ProcessXMLNode(xmlNodePtr node) {
	XMLElement element;

	if (!node)
		return element;

	// Handle text nodes differently
	if (node->type == XML_TEXT_NODE) {
		element.name = "#text";
		if (node->content) {
			element.text_content = std::string((const char *)node->content);
		}
		element.line_number = xmlGetLineNo(node);
		return element;
	}

	// Set name
	if (node->name) {
		element.name = std::string((const char *)node->name);
	}

	// Set text content (for element nodes, get direct text content only)
	if (node->type == XML_ELEMENT_NODE) {
		// Get only direct text children, not all descendants
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_TEXT_NODE && child->content) {
				element.text_content += std::string((const char *)child->content);
			}
		}
	} else {
		xmlChar *content = xmlNodeGetContent(node);
		if (content) {
			element.text_content = std::string((const char *)content);
			xmlFree(content);
		}
	}

	// Set attributes
	for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
		if (attr->name && attr->children && attr->children->content) {
			std::string attr_name((const char *)attr->name);
			std::string attr_value((const char *)attr->children->content);
			element.attributes[attr_name] = attr_value;
		}
	}

	// Set namespace URI
	if (node->ns && node->ns->href) {
		element.namespace_uri = std::string((const char *)node->ns->href);
	}

	// Set path
	element.path = GetNodePath(node);

	// Set line number
	element.line_number = xmlGetLineNo(node);

	return element;
}

std::vector<XMLElement> XMLUtils::ExtractByXPath(const std::string &xml_str, const std::string &xpath) {
	std::vector<XMLElement> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	// XPath evaluation (errors already suppressed during document parsing)
	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (xpath_obj && xpath_obj->nodesetval) {
		for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
			xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
			if (node) {
				results.push_back(ProcessXMLNode(node));
			}
		}
	}

	if (xpath_obj) {
		xmlXPathFreeObject(xpath_obj);
	}

	return results;
}

std::vector<XMLElement> XMLUtils::ExtractByXPath(const std::string &xml_str, const std::string &xpath,
                                                 const case_insensitive_map_t<string> &namespaces) {
	std::vector<XMLElement> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	// Register custom namespaces
	xml_doc.RegisterCustomNamespaces(namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (xpath_obj && xpath_obj->nodesetval) {
		for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
			xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
			if (node) {
				results.push_back(ProcessXMLNode(node));
			}
		}
	}

	if (xpath_obj) {
		xmlXPathFreeObject(xpath_obj);
	}

	return results;
}

std::vector<XMLElement> XMLUtils::ExtractByXPath(const std::string &xml_str, const std::string &xpath,
                                                 const NamespaceConfig &ns_config) {
	std::vector<XMLElement> results;

	// Determine the effective XML to parse
	std::string effective_xml = xml_str;
	case_insensitive_map_t<string> namespaces_to_inject;

	// Handle AUTO mode: inject namespace declarations for undeclared prefixes
	if (ns_config.mode == NamespaceMode::AUTO) {
		auto doc_prefixes = DetectDocumentPrefixes(xml_str);
		auto xpath_prefixes = DetectXPathPrefixes(xpath);

		std::set<std::string> all_prefixes;
		all_prefixes.insert(doc_prefixes.begin(), doc_prefixes.end());
		all_prefixes.insert(xpath_prefixes.begin(), xpath_prefixes.end());

		for (const auto &prefix : all_prefixes) {
			if (!DeclaresNamespacePrefix(xml_str, prefix)) {
				std::string uri = GetCommonNamespaceURI(prefix);
				if (uri.empty()) {
					uri = "urn:mock:" + prefix;
				}
				namespaces_to_inject[prefix] = uri;
			}
		}
	}

	// When explicit custom namespaces are provided, also inject them for undeclared prefixes
	if (ns_config.HasCustomNamespaces()) {
		for (const auto &ns : ns_config.custom_namespaces) {
			if (!DeclaresNamespacePrefix(xml_str, ns.first)) {
				namespaces_to_inject[ns.first] = ns.second;
			}
		}
	}

	if (!namespaces_to_inject.empty()) {
		effective_xml = InjectNamespaceDeclarations(xml_str, namespaces_to_inject);
	}

	XMLDocRAII xml_doc(effective_xml);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	xml_doc.RegisterCustomNamespaces(ns_config.custom_namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (xpath_obj && xpath_obj->nodesetval) {
		for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
			xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
			if (node) {
				results.push_back(ProcessXMLNode(node));
			}
		}
	}

	if (xpath_obj) {
		xmlXPathFreeObject(xpath_obj);
	}

	return results;
}

std::string XMLUtils::ExtractTextByXPath(const std::string &xml_str, const std::string &xpath) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	// XPath evaluation (errors already suppressed during document parsing)
	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(xml_doc.xpath_ctx, xpath);

	std::string result;
	if (xpath_obj) {
		if (!XPathScalarString(xpath_obj, result) && xpath_obj->nodesetval && xpath_obj->nodesetval->nodeNr > 0) {
			xmlNodePtr node = xpath_obj->nodesetval->nodeTab[0];
			if (node) {
				xmlChar *content = xmlNodeGetContent(node);
				if (content) {
					result = std::string((const char *)content);
					xmlFree(content);
				}
			}
		}
		xmlXPathFreeObject(xpath_obj);
	}

	return result;
}

std::string XMLUtils::ExtractTextByXPath(const std::string &xml_str, const std::string &xpath,
                                         const case_insensitive_map_t<string> &namespaces) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	xml_doc.RegisterCustomNamespaces(namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(xml_doc.xpath_ctx, xpath);

	std::string result;
	if (xpath_obj) {
		if (!XPathScalarString(xpath_obj, result) && xpath_obj->nodesetval && xpath_obj->nodesetval->nodeNr > 0) {
			xmlNodePtr node = xpath_obj->nodesetval->nodeTab[0];
			if (node) {
				xmlChar *content = xmlNodeGetContent(node);
				if (content) {
					result = std::string((const char *)content);
					xmlFree(content);
				}
			}
		}
		xmlXPathFreeObject(xpath_obj);
	}

	return result;
}

std::vector<std::string> XMLUtils::ExtractAllTextByXPath(const std::string &xml_str, const std::string &xpath) {
	std::vector<std::string> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(xml_doc.xpath_ctx, xpath);

	std::string scalar;
	if (XPathScalarString(xpath_obj, scalar)) {
		results.push_back(scalar);
	}
	if (xpath_obj) {
		if (xpath_obj->nodesetval) {
			for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
				xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
				if (node) {
					xmlChar *content = xmlNodeGetContent(node);
					if (content) {
						results.push_back(std::string((const char *)content));
						xmlFree(content);
					}
				}
			}
		}
		xmlXPathFreeObject(xpath_obj);
	}

	return results;
}

std::vector<std::string> XMLUtils::ExtractAllTextByXPath(const std::string &xml_str, const std::string &xpath,
                                                         const case_insensitive_map_t<string> &namespaces) {
	std::vector<std::string> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	xml_doc.RegisterCustomNamespaces(namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(xml_doc.xpath_ctx, xpath);

	std::string scalar;
	if (XPathScalarString(xpath_obj, scalar)) {
		results.push_back(scalar);
	}
	if (xpath_obj) {
		if (xpath_obj->nodesetval) {
			for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
				xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
				if (node) {
					xmlChar *content = xmlNodeGetContent(node);
					if (content) {
						results.push_back(std::string((const char *)content));
						xmlFree(content);
					}
				}
			}
		}
		xmlXPathFreeObject(xpath_obj);
	}

	return results;
}

std::vector<std::pair<bool, std::string>> XMLUtils::ExtractTextByXPathEach(const std::string &xml_str,
                                                                           const std::string &context_xpath,
                                                                           const std::string &relative_xpath) {
	std::vector<std::pair<bool, std::string>> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	// COMPILE THE RELATIVE PATH ONCE, BEFORE ANYTHING ELSE IS ALLOCATED.
	//
	// Three reasons, all from review of the first version, which called EvalXPathChecked inside
	// the loop:
	//   1. that recompiles the identical expression once per context node -- a measure with
	//      forty notes paid forty compiles per row;
	//   2. EvalXPathChecked THROWS on an invalid expression, and a throw from inside the loop
	//      leaked ctx_obj, since XMLDocRAII frees the doc and context but not the nodeset object.
	//      Reachable because relative_xpath is user-supplied, unlike the constant paths at the
	//      other nested-eval call sites;
	//   3. worst of the three, it made the error DATA-DEPENDENT: an invalid relative path with an
	//      empty context nodeset was silently accepted because the loop never ran, so whether a
	//      malformed XPath was reported depended on whether the document happened to match the
	//      context path.
	//
	// Compiling first fixes all three: one compile, a deterministic error, and nothing allocated
	// yet to leak when it throws.
	RejectNulInXPath(relative_xpath);
	xmlXPathCompExprPtr rel_compiled = xmlXPathCtxtCompile(xml_doc.xpath_ctx, BAD_CAST relative_xpath.c_str());
	if (!rel_compiled) {
		throw InvalidInputException("Invalid XPath expression: '%s'", relative_xpath);
	}

	// The context path can still throw from EvalXPathChecked, and rel_compiled is live by now.
	xmlXPathObjectPtr ctx_obj = nullptr;
	try {
		ctx_obj = EvalXPathChecked(xml_doc.xpath_ctx, context_xpath);
	} catch (...) {
		xmlXPathFreeCompExpr(rel_compiled);
		throw;
	}
	if (!ctx_obj) {
		xmlXPathFreeCompExpr(rel_compiled);
		return results;
	}

	if (ctx_obj->nodesetval) {
		// The relative path is evaluated with xpath_ctx->node pointing at each context node in
		// turn, which is how libxml2 expresses "relative to this element". Saved and restored
		// because the context is shared for the lifetime of the document, and leaving it pointed
		// at the last match would silently change the meaning of any later evaluation.
		xmlNodePtr saved_node = xml_doc.xpath_ctx->node;
		for (int i = 0; i < ctx_obj->nodesetval->nodeNr; i++) {
			xmlNodePtr node = ctx_obj->nodesetval->nodeTab[i];
			if (!node) {
				// Still emit an entry: the caller's alignment depends on the count matching the
				// context nodeset exactly, so a skipped entry would shift everything after it.
				results.emplace_back(false, std::string());
				continue;
			}
			xml_doc.xpath_ctx->node = node;
			bool found = false;
			std::string text;
			// Pre-compiled, so this cannot throw and the loop body needs no cleanup handler.
			xmlXPathObjectPtr rel_obj = xmlXPathCompiledEval(rel_compiled, xml_doc.xpath_ctx);
			if (rel_obj) {
				if (XPathScalarString(rel_obj, text)) {
					// count(b), string(@id) and the like have a value for every context node.
					found = true;
				} else if (rel_obj->nodesetval && rel_obj->nodesetval->nodeNr > 0) {
					// FIRST match only, matching the `list[1]` idiom callers already use for the
					// single-value case. A context node with two matches is a document we cannot
					// represent one-to-one; callers needing all of them want ExtractAllTextByXPath.
					xmlNodePtr first = rel_obj->nodesetval->nodeTab[0];
					if (first) {
						xmlChar *content = xmlNodeGetContent(first);
						if (content) {
							text.assign(reinterpret_cast<const char *>(content));
							xmlFree(content);
							found = true;
						}
					}
				}
				xmlXPathFreeObject(rel_obj);
			}
			results.emplace_back(found, text);
		}
		xml_doc.xpath_ctx->node = saved_node;
	}

	xmlXPathFreeObject(ctx_obj);
	xmlXPathFreeCompExpr(rel_compiled);
	return results;
}
std::vector<std::string> XMLUtils::ExtractAllTextByXPath(const std::string &xml_str, const std::string &xpath,
                                                         const NamespaceConfig &ns_config) {
	std::vector<std::string> results;

	// Determine the effective XML to parse
	std::string effective_xml = xml_str;
	case_insensitive_map_t<string> namespaces_to_inject;

	// Handle AUTO mode: inject namespace declarations for undeclared prefixes
	if (ns_config.mode == NamespaceMode::AUTO) {
		// Scan for prefixes used in the document
		auto doc_prefixes = DetectDocumentPrefixes(xml_str);

		// Also detect prefixes used in XPath
		auto xpath_prefixes = DetectXPathPrefixes(xpath);

		// Combine both sets
		std::set<std::string> all_prefixes;
		all_prefixes.insert(doc_prefixes.begin(), doc_prefixes.end());
		all_prefixes.insert(xpath_prefixes.begin(), xpath_prefixes.end());

		// Build namespace map for undeclared prefixes
		for (const auto &prefix : all_prefixes) {
			// Check if already declared in document
			if (!DeclaresNamespacePrefix(xml_str, prefix)) {
				// Not declared - look up in common namespaces or create mock
				std::string uri = GetCommonNamespaceURI(prefix);
				if (uri.empty()) {
					// Create mock namespace
					uri = "urn:mock:" + prefix;
				}
				namespaces_to_inject[prefix] = uri;
			}
		}
	}

	// When explicit custom namespaces are provided, also inject them for undeclared prefixes
	// This allows users to provide MAP namespaces for prefixes that aren't declared in the document
	if (ns_config.HasCustomNamespaces()) {
		for (const auto &ns : ns_config.custom_namespaces) {
			// Check if this prefix is declared in the document
			if (!DeclaresNamespacePrefix(xml_str, ns.first)) {
				// Not declared - inject the user-provided namespace
				namespaces_to_inject[ns.first] = ns.second;
			}
		}
	}

	// Inject namespace declarations into the document if we have any
	if (!namespaces_to_inject.empty()) {
		effective_xml = InjectNamespaceDeclarations(xml_str, namespaces_to_inject);
	}

	XMLDocRAII xml_doc(effective_xml);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	// Register custom namespaces if provided (for declared namespaces in the document)
	xml_doc.RegisterCustomNamespaces(ns_config.custom_namespaces);

	// Evaluate XPath
	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(xml_doc.xpath_ctx, xpath);

	std::string scalar;
	if (XPathScalarString(xpath_obj, scalar)) {
		results.push_back(scalar);
	}
	if (xpath_obj) {
		if (xpath_obj->nodesetval) {
			for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
				xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
				if (node) {
					xmlChar *content = xmlNodeGetContent(node);
					if (content) {
						results.push_back(std::string((const char *)content));
						xmlFree(content);
					}
				}
			}
		}
		xmlXPathFreeObject(xpath_obj);
	}

	return results;
}

std::string XMLUtils::PrettyPrintXML(const std::string &xml_str) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid()) {
		return xml_str; // Return original if parsing fails
	}

	xmlChar *formatted_str = nullptr;
	int size = 0;
	xmlDocDumpFormatMemory(xml_doc.doc, &formatted_str, &size, 1); // format=1 for pretty printing

	XMLCharPtr formatted_ptr(formatted_str); // DuckDB-style smart pointer
	return formatted_ptr ? std::string(reinterpret_cast<const char *>(formatted_ptr.get())) : xml_str;
}

std::string XMLUtils::MinifyXML(const std::string &xml_str) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid()) {
		return xml_str; // Return original if parsing fails
	}

	xmlChar *minified_str = nullptr;
	int size = 0;
	xmlDocDumpMemory(xml_doc.doc, &minified_str, &size); // No formatting

	XMLCharPtr minified_ptr(minified_str); // DuckDB-style smart pointer
	return minified_ptr ? std::string(reinterpret_cast<const char *>(minified_ptr.get())) : xml_str;
}

bool XMLUtils::ValidateXMLSchema(const std::string &xml_str, const std::string &xsd_schema) {
	// Fail-closed entity loader must be installed before parsing the caller-supplied XSD:
	// an <xs:import>/<xs:include schemaLocation="file://..."> (or external DTD) would otherwise
	// make libxml2 open arbitrary local files (GHSA-vf8w-rr6w-h445). The schema parser takes no
	// XML_PARSE_* options, so the external entity loader is the only interception point.
	EnsureSecureParsing();
	// Parse the XSD schema using DuckDB-style smart pointers
	XMLSchemaParserPtr parser_ctx(xmlSchemaNewMemParserCtxt(xsd_schema.c_str(), xsd_schema.length()));
	if (!parser_ctx) {
		return false;
	}

	// Set silent error handler for schema parsing
	xmlSchemaSetParserErrors(parser_ctx.get(), XMLSilentSchemaErrorHandler, XMLSilentSchemaErrorHandler, nullptr);

	XMLSchemaPtr schema(xmlSchemaParse(parser_ctx.get()));
	if (!schema) {
		return false;
	}

	// Create validation context
	XMLSchemaValidPtr valid_ctx(xmlSchemaNewValidCtxt(schema.get()));
	if (!valid_ctx) {
		return false;
	}

	// Set silent error handler for validation
	xmlSchemaSetValidErrors(valid_ctx.get(), XMLSilentSchemaErrorHandler, XMLSilentSchemaErrorHandler, nullptr);

	// Parse and validate the XML document
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid()) {
		return false;
	}

	int validation_result = xmlSchemaValidateDoc(valid_ctx.get(), xml_doc.doc);

	return (validation_result == 0);
}

std::vector<XMLComment> XMLUtils::ExtractComments(const std::string &xml_str) {
	std::vector<XMLComment> comments;
	XMLDocRAII xml_doc(xml_str);

	if (!xml_doc.IsValid()) {
		return comments;
	}

	std::function<void(xmlNodePtr)> traverse_comments = [&](xmlNodePtr node) {
		for (xmlNodePtr cur = node; cur; cur = cur->next) {
			if (cur->type == XML_COMMENT_NODE) {
				XMLComment comment;
				if (cur->content) {
					comment.content = std::string((const char *)cur->content);
				}
				comment.line_number = xmlGetLineNo(cur);
				comments.push_back(comment);
			}

			// Traverse children
			if (cur->children) {
				traverse_comments(cur->children);
			}
		}
	};

	// Start from the document children to catch comments at document level
	xmlNodePtr doc_children = xml_doc.doc->children;
	if (doc_children) {
		traverse_comments(doc_children);
	}

	return comments;
}

std::vector<XMLComment> XMLUtils::ExtractCData(const std::string &xml_str) {
	std::vector<XMLComment> cdata_sections;
	XMLDocRAII xml_doc(xml_str);

	if (!xml_doc.IsValid()) {
		return cdata_sections;
	}

	std::function<void(xmlNodePtr)> traverse_cdata = [&](xmlNodePtr node) {
		for (xmlNodePtr cur = node; cur; cur = cur->next) {
			if (cur->type == XML_CDATA_SECTION_NODE) {
				XMLComment cdata;
				if (cur->content) {
					cdata.content = std::string((const char *)cur->content);
				}
				cdata.line_number = xmlGetLineNo(cur);
				cdata_sections.push_back(cdata);
			}

			// Traverse children
			if (cur->children) {
				traverse_cdata(cur->children);
			}
		}
	};

	// Start from the document children to catch CDATA at all levels
	xmlNodePtr doc_children = xml_doc.doc->children;
	if (doc_children) {
		traverse_cdata(doc_children);
	}

	return cdata_sections;
}

std::vector<XMLNamespace> XMLUtils::ExtractNamespaces(const std::string &xml_str) {
	std::vector<XMLNamespace> namespaces;
	XMLDocRAII xml_doc(xml_str);

	if (!xml_doc.IsValid()) {
		return namespaces;
	}

	std::set<std::pair<std::string, std::string>> seen_namespaces;

	std::function<void(xmlNodePtr)> traverse_namespaces = [&](xmlNodePtr node) {
		for (xmlNodePtr cur = node; cur; cur = cur->next) {
			// Check node's namespace
			if (cur->ns && cur->ns->href) {
				std::string prefix = cur->ns->prefix ? std::string((const char *)cur->ns->prefix) : "";
				std::string uri = std::string((const char *)cur->ns->href);

				if (seen_namespaces.find({prefix, uri}) == seen_namespaces.end()) {
					seen_namespaces.insert({prefix, uri});
					XMLNamespace ns;
					ns.prefix = prefix;
					ns.uri = uri;
					namespaces.push_back(ns);
				}
			}

			// Check namespace declarations
			for (xmlNsPtr ns = cur->nsDef; ns; ns = ns->next) {
				if (ns->href) {
					std::string prefix = ns->prefix ? std::string((const char *)ns->prefix) : "";
					std::string uri = std::string((const char *)ns->href);

					if (seen_namespaces.find({prefix, uri}) == seen_namespaces.end()) {
						seen_namespaces.insert({prefix, uri});
						XMLNamespace namespace_decl;
						namespace_decl.prefix = prefix;
						namespace_decl.uri = uri;
						namespaces.push_back(namespace_decl);
					}
				}
			}

			// Traverse children
			if (cur->children) {
				traverse_namespaces(cur->children);
			}
		}
	};

	traverse_namespaces(xmlDocGetRootElement(xml_doc.doc));
	return namespaces;
}

XMLStats XMLUtils::GetXMLStats(const std::string &xml_str) {
	XMLStats stats = {0, 0, 0, 0, 0};
	XMLDocRAII xml_doc(xml_str);

	if (!xml_doc.IsValid()) {
		return stats;
	}

	stats.size_bytes = xml_str.length();
	std::set<std::string> unique_namespaces;

	std::function<void(xmlNodePtr, int)> traverse_stats = [&](xmlNodePtr node, int depth) {
		stats.max_depth = std::max(stats.max_depth, (int64_t)depth);

		for (xmlNodePtr cur = node; cur; cur = cur->next) {
			if (cur->type == XML_ELEMENT_NODE) {
				stats.element_count++;

				// Count attributes
				for (xmlAttrPtr attr = cur->properties; attr; attr = attr->next) {
					stats.attribute_count++;
				}

				// Track namespaces
				if (cur->ns && cur->ns->href) {
					unique_namespaces.insert(std::string((const char *)cur->ns->href));
				}

				// Traverse element children only for depth calculation
				if (cur->children) {
					traverse_stats(cur->children, depth + 1);
				}
			}
		}
	};

	traverse_stats(xmlDocGetRootElement(xml_doc.doc), 1);
	stats.namespace_count = unique_namespaces.size();

	return stats;
}

std::string XMLUtils::EscapeJSONText(const std::string &str) {
	std::string out;
	out.reserve(str.size() + 8);
	// Iterate as unsigned char: with a signed char, bytes above 0x7F compare as negative
	// and the < 0x20 test below would be implementation-defined.
	for (unsigned char c : str) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		default:
			if (c < 0x20) {
				char buf[7];
				snprintf(buf, sizeof(buf), "\\u%04x", c);
				out += buf;
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	return out;
}

std::string XMLUtils::XMLToJSON(const std::string &xml_str) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid()) {
		return "{}";
	}

	std::function<std::string(xmlNodePtr, bool)> node_to_json = [&](xmlNodePtr node, bool is_root) -> std::string {
		if (!node || node->type != XML_ELEMENT_NODE) {
			return "null";
		}

		std::string node_name = std::string((const char *)node->name);
		std::string result = "{";

		// Add attributes if any
		bool has_content = false;
		for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
			if (has_content)
				result += ",";
			std::string attr_name = std::string((const char *)attr->name);

			XMLCharPtr attr_value(xmlNodeListGetString(xml_doc.doc, attr->children, 1)); // DuckDB-style smart pointer
			std::string attr_val = attr_value ? std::string(reinterpret_cast<const char *>(attr_value.get())) : "";

			result += "\"@" + EscapeJSONString(attr_name) + "\":\"" + EscapeJSONString(attr_val) + "\"";
			has_content = true;
		}

		// Get direct text content only (not including children text)
		// Include both XML_TEXT_NODE and XML_CDATA_SECTION_NODE (GitHub Issue #63)
		std::string direct_text;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if ((child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) && child->content) {
				direct_text += std::string((const char *)child->content);
			}
		}

		// Clean up whitespace
		direct_text.erase(0, direct_text.find_first_not_of(" \t\n\r"));
		direct_text.erase(direct_text.find_last_not_of(" \t\n\r") + 1);

		if (!direct_text.empty()) {
			if (has_content)
				result += ",";
			result += "\"#text\":\"" + EscapeJSONString(direct_text) + "\"";
			has_content = true;
		}

		// Add children elements
		std::map<std::string, std::vector<std::string>> children_by_name;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				std::string child_name = std::string((const char *)child->name);
				std::string child_json = node_to_json(child, false);
				children_by_name[child_name].push_back(child_json);
			}
		}

		for (const auto &child_group : children_by_name) {
			if (has_content)
				result += ",";

			if (child_group.second.size() == 1) {
				result += "\"" + EscapeJSONString(child_group.first) + "\":" + child_group.second[0];
			} else {
				result += "\"" + EscapeJSONString(child_group.first) + "\":[";
				for (size_t i = 0; i < child_group.second.size(); i++) {
					if (i > 0)
						result += ",";
					result += child_group.second[i];
				}
				result += "]";
			}
			has_content = true;
		}

		result += "}";

		// For the root element, wrap it with the element name
		if (is_root) {
			return "{\"" + EscapeJSONString(node_name) + "\":" + result + "}";
		}

		return result;
	};

	xmlNodePtr root = xmlDocGetRootElement(xml_doc.doc);
	if (root) {
		return node_to_json(root, true);
	}

	return "{}";
}

std::string XMLUtils::XMLToJSON(const std::string &xml_str, const XMLToJSONOptions &options) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid()) {
		return "{}";
	}

	// Create a set for fast lookup of force_list elements
	std::unordered_set<std::string> force_list_set(options.force_list.begin(), options.force_list.end());

	auto qualified_name = [&](const xmlChar *local, xmlNsPtr ns) {
		std::string local_name(reinterpret_cast<const char *>(local));
		if (options.namespaces == "strip") {
			// Strip namespaces: use local name only
			return local_name;
		} else if (options.namespaces == "expand" && ns && ns->href) {
			// Expand: use full URI as prefix
			return std::string(reinterpret_cast<const char *>(ns->href)) + ":" + local_name;
		} else if (options.namespaces == "keep" && ns && ns->prefix) {
			// Keep: preserve namespace prefix
			return std::string(reinterpret_cast<const char *>(ns->prefix)) + ":" + local_name;
		}
		return local_name;
	};
	auto append_quoted = [](std::string &out, const std::string &text) {
		out += '"';
		AppendJSONEscaped(out, text);
		out += '"';
	};

	// An element that ends up empty under empty_elements 'null' or 'string' truncates back to
	// where it started.
	std::function<void(xmlNodePtr, bool, std::string &)> write_node = [&](xmlNodePtr node, bool is_root,
	                                                                      std::string &out) {
		size_t start = out.size();
		if (is_root) {
			out += '{';
			append_quoted(out, qualified_name(node->name, node->ns));
			out += ':';
		}
		out += '{';

		// Add attributes if any
		bool has_content = false;
		for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
			if (has_content) {
				out += ',';
			}
			XMLCharPtr attr_value(xmlNodeListGetString(xml_doc.doc, attr->children, 1));
			append_quoted(out, options.attr_prefix + qualified_name(attr->name, attr->ns));
			out += ':';
			append_quoted(out, attr_value ? std::string(reinterpret_cast<const char *>(attr_value.get())) : "");
			has_content = true;
		}

		// Add namespace declarations if xmlns_key is set and this is the root
		if (is_root && !options.xmlns_key.empty()) {
			std::map<std::string, std::string> namespaces;
			for (xmlNsPtr ns = node->nsDef; ns; ns = ns->next) {
				std::string prefix = ns->prefix ? std::string((const char *)ns->prefix) : "";
				std::string href = ns->href ? std::string((const char *)ns->href) : "";
				if (!href.empty()) {
					namespaces[prefix] = href;
				}
			}
			if (!namespaces.empty()) {
				if (has_content) {
					out += ',';
				}
				append_quoted(out, options.xmlns_key);
				out += ":{";
				bool first_ns = true;
				for (const auto &ns_pair : namespaces) {
					if (!first_ns) {
						out += ',';
					}
					append_quoted(out, ns_pair.first);
					out += ':';
					append_quoted(out, ns_pair.second);
					first_ns = false;
				}
				out += '}';
				has_content = true;
			}
		}

		// Get direct text content only (not including children text)
		// Include both XML_TEXT_NODE and XML_CDATA_SECTION_NODE (GitHub Issue #63)
		std::string direct_text;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if ((child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) && child->content) {
				direct_text += reinterpret_cast<const char *>(child->content);
			}
		}

		// Clean up whitespace
		direct_text.erase(0, direct_text.find_first_not_of(" \t\n\r"));
		direct_text.erase(direct_text.find_last_not_of(" \t\n\r") + 1);

		if (!direct_text.empty()) {
			if (has_content) {
				out += ',';
			}
			append_quoted(out, options.text_key);
			out += ':';
			append_quoted(out, direct_text);
			has_content = true;
		}

		std::map<std::string, std::vector<xmlNodePtr>> children_by_name;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				children_by_name[qualified_name(child->name, child->ns)].push_back(child);
			}
		}

		for (const auto &child_group : children_by_name) {
			if (has_content) {
				out += ',';
			}
			append_quoted(out, child_group.first);
			out += ':';

			// Check if this element should be forced to a list OR has multiple instances
			bool should_be_array = force_list_set.count(child_group.first) > 0 || child_group.second.size() > 1;
			if (should_be_array) {
				out += '[';
				for (size_t i = 0; i < child_group.second.size(); i++) {
					if (i > 0) {
						out += ',';
					}
					write_node(child_group.second[i], false, out);
				}
				out += ']';
			} else {
				write_node(child_group.second[0], false, out);
			}
			has_content = true;
		}

		// Handle empty elements if no content was added
		if (!has_content) {
			if (options.empty_elements == "null") {
				out.resize(start);
				out += "null";
				return;
			} else if (options.empty_elements == "string") {
				out.resize(start);
				out += "\"\"";
				return;
			}
			// Default "object" case - return empty object
		}

		out += '}';
		if (is_root) {
			out += '}';
		}
	};

	xmlNodePtr root = xmlDocGetRootElement(xml_doc.doc);
	if (root) {
		std::string json;
		json.reserve(xml_str.size());
		write_node(root, true, json);
		return json;
	}

	return "{}";
}

std::string XMLUtils::JSONToXML(const std::string &json_str) {
	if (json_str.empty() || json_str == "{}") {
		return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<root></root>";
	}

	yyjson_doc *json_doc = yyjson_read(json_str.c_str(), json_str.size(), 0);
	if (!json_doc) {
		return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<root></root>";
	}

	XMLDocPtr doc(xmlNewDoc(BAD_CAST "1.0"));
	if (!doc) {
		yyjson_doc_free(json_doc);
		return "<?xml version=\"1.0\"?>\n<root></root>\n";
	}

	// The recursion follows the JSON nesting, so crafted input overflowed the stack. Stop at libxml2's
	// own parse depth: deeper output is XML that no webbed function can read back. The flag unwinds
	// without throwing, so every node made so far stays in the tree and the document frees it.
	static constexpr int MAX_JSON_DEPTH = 256; // libxml2's xmlParserMaxDepth
	bool too_deep = false;
	// JSON keys become element and attribute names verbatim, so a key such as "a><evil/><b" injected
	// markup into the xml-typed output. A key that is not an XML Name stops the walk the same way.
	bool has_bad_name = false;
	std::string bad_name;
	const char *bad_name_kind = "element";
	auto is_xml_name = [](const std::string &name) {
		return !name.empty() && name.find('\0') == std::string::npos &&
		       xmlValidateName(reinterpret_cast<const xmlChar *>(name.c_str()), 0) == 0;
	};
	std::function<xmlNodePtr(yyjson_val *, const std::string &, xmlDocPtr, int)> json_to_node =
	    [&](yyjson_val *val, const std::string &node_name, xmlDocPtr document, int depth) -> xmlNodePtr {
		if (depth > MAX_JSON_DEPTH) {
			too_deep = true;
		}
		if (!too_deep && !has_bad_name && !is_xml_name(node_name)) {
			has_bad_name = true;
			bad_name = node_name;
		}
		if (too_deep || has_bad_name) {
			return nullptr;
		}
		xmlNodePtr node = xmlNewNode(nullptr, BAD_CAST node_name.c_str());
		if (!node) {
			return nullptr;
		}

		if (!val || yyjson_is_null(val)) {
			return node;
		}

		if (yyjson_is_str(val)) {
			std::string str_content(yyjson_get_str(val), yyjson_get_len(val));
			xmlNodePtr text_node = NewXMLTextNode(str_content);
			if (text_node) {
				xmlAddChild(node, text_node);
			}
			return node;
		}

		if (yyjson_is_arr(val)) {
			size_t idx, max;
			yyjson_val *elem;
			yyjson_arr_foreach(val, idx, max, elem) {
				xmlNodePtr child = json_to_node(elem, node_name, document, depth + 1);
				if (child) {
					xmlAddChild(node, child);
				}
			}
			xmlNodeSetName(node, BAD_CAST(node_name + "_list").c_str());
			return node;
		}

		if (yyjson_is_obj(val)) {
			std::map<std::string, yyjson_val *> properties;
			size_t idx, max;
			yyjson_val *k, *v;
			yyjson_obj_foreach(val, idx, max, k, v) {
				if (yyjson_is_str(k)) {
					properties[std::string(yyjson_get_str(k), yyjson_get_len(k))] = v;
				}
			}

			std::string text_content;
			for (const auto &prop : properties) {
				if (!prop.first.empty() && prop.first[0] == '@') {
					std::string attr_name = prop.first.substr(1);
					std::string attr_value;
					if (yyjson_is_str(prop.second)) {
						attr_value = std::string(yyjson_get_str(prop.second), yyjson_get_len(prop.second));
					} else {
						size_t len = 0;
						char *s = yyjson_val_write(prop.second, 0, &len);
						if (s) {
							attr_value = std::string(s, len);
							free(s);
						}
					}
					if (!is_xml_name(attr_name)) {
						if (!has_bad_name) {
							has_bad_name = true;
							bad_name = attr_name;
							bad_name_kind = "attribute";
						}
						return node;
					}
					xmlSetProp(node, BAD_CAST attr_name.c_str(), BAD_CAST ReplaceNulForXML(attr_value).c_str());
				} else if (prop.first == "#text") {
					if (yyjson_is_str(prop.second)) {
						text_content = std::string(yyjson_get_str(prop.second), yyjson_get_len(prop.second));
					} else {
						size_t len = 0;
						char *s = yyjson_val_write(prop.second, 0, &len);
						if (s) {
							text_content = std::string(s, len);
							free(s);
						}
					}
				} else {
					xmlNodePtr child = json_to_node(prop.second, prop.first, document, depth + 1);
					if (child) {
						xmlAddChild(node, child);
					}
				}
			}

			if (!text_content.empty()) {
				xmlNodePtr text_node = NewXMLTextNode(text_content);
				if (text_node) {
					xmlAddChild(node, text_node);
				}
			}

			return node;
		}

		if (yyjson_is_bool(val)) {
			xmlNodePtr text_node = xmlNewText(BAD_CAST(yyjson_get_bool(val) ? "true" : "false"));
			if (text_node) {
				xmlAddChild(node, text_node);
			}
		} else if (yyjson_is_num(val)) {
			size_t len = 0;
			char *num_str = yyjson_val_write(val, 0, &len);
			if (num_str) {
				xmlNodePtr text_node = xmlNewText(BAD_CAST num_str);
				if (text_node) {
					xmlAddChild(node, text_node);
				}
				free(num_str);
			}
		}

		return node;
	};

	yyjson_val *root = yyjson_doc_get_root(json_doc);
	std::string root_element_name = "root";
	yyjson_val *actual_content = root;

	if (yyjson_is_obj(root) && yyjson_obj_size(root) == 1) {
		size_t idx, max;
		yyjson_val *k, *v;
		yyjson_obj_foreach(root, idx, max, k, v) {
			if (yyjson_is_str(k) && (yyjson_is_obj(v) || yyjson_is_arr(v))) {
				root_element_name = std::string(yyjson_get_str(k), yyjson_get_len(k));
				actual_content = v;
			}
			break;
		}
	}

	xmlNodePtr root_node = json_to_node(actual_content, root_element_name, doc.get(), 0);
	if (root_node) {
		xmlDocSetRootElement(doc.get(), root_node);
	}

	yyjson_doc_free(json_doc);
	if (too_deep) {
		throw InvalidInputException("Cannot convert JSON to XML: it is nested deeper than %d levels", MAX_JSON_DEPTH);
	}
	if (has_bad_name) {
		throw InvalidInputException("Cannot convert JSON to XML: key '%s' is not a valid XML %s name", bad_name,
		                            bad_name_kind);
	}

	xmlChar *xml_string = nullptr;
	int size = 0;
	xmlDocDumpFormatMemoryEnc(doc.get(), &xml_string, &size, "UTF-8", 0);

	XMLCharPtr xml_ptr(xml_string);
	std::string result = xml_ptr ? std::string(reinterpret_cast<const char *>(xml_ptr.get()))
	                             : "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<root></root>";

	if (!result.empty() && result.back() == '\n') {
		result.pop_back();
	}

	return result;
}

std::string XMLUtils::ExtractXMLFragment(const std::string &xml_str, const std::string &xpath) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	std::string fragment_xml;

	// Return only the first matching node
	if (xpath_obj->nodesetval->nodeNr > 0) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[0];
		if (node) {
			// Create a temporary document for dumping this node
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				// Copy the node to avoid ownership issues
				xmlNodePtr copied_node = xmlCopyNode(node, 1); // 1 = recursive copy
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					// Dump the node as XML string
					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						// Remove XML declaration from individual nodes
						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							// Remove leading whitespace/newlines
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						// Remove trailing whitespace/newlines
						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						fragment_xml = node_xml;
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return fragment_xml;
}

std::string XMLUtils::ExtractXMLFragment(const std::string &xml_str, const std::string &xpath,
                                         const case_insensitive_map_t<string> &namespaces) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	xml_doc.RegisterCustomNamespaces(namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	std::string fragment_xml;

	if (xpath_obj->nodesetval->nodeNr > 0) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[0];
		if (node) {
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				xmlNodePtr copied_node = xmlCopyNode(node, 1);
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						fragment_xml = node_xml;
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return fragment_xml;
}

std::string XMLUtils::ExtractXMLFragmentAll(const std::string &xml_str, const std::string &xpath) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	std::string fragment_xml;

	// Return ALL matching nodes, separated by newlines
	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			// Create a temporary document for dumping this node
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				// Copy the node to avoid ownership issues
				xmlNodePtr copied_node = xmlCopyNode(node, 1); // 1 = recursive copy
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					// Dump the node as XML string
					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						// Remove XML declaration from individual nodes
						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							// Remove leading whitespace/newlines
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						// Remove trailing whitespace/newlines
						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						if (!fragment_xml.empty()) {
							fragment_xml += "\n";
						}
						fragment_xml += node_xml;
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);

	// Add trailing newline for consistent string splitting
	if (!fragment_xml.empty()) {
		fragment_xml += "\n";
	}

	return fragment_xml;
}

std::string XMLUtils::ExtractXMLFragmentAll(const std::string &xml_str, const std::string &xpath,
                                            const case_insensitive_map_t<string> &namespaces) {
	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	xml_doc.RegisterCustomNamespaces(namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	std::string fragment_xml;

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				xmlNodePtr copied_node = xmlCopyNode(node, 1);
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						if (!fragment_xml.empty()) {
							fragment_xml += "\n";
						}
						fragment_xml += node_xml;
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);

	if (!fragment_xml.empty()) {
		fragment_xml += "\n";
	}

	return fragment_xml;
}

std::string XMLUtils::ExtractXMLFragmentAll(const std::string &xml_str, const std::string &xpath,
                                            const NamespaceConfig &ns_config) {
	// Determine the effective XML to parse
	std::string effective_xml = xml_str;
	case_insensitive_map_t<string> namespaces_to_inject;

	// Handle AUTO mode: inject namespace declarations for undeclared prefixes
	if (ns_config.mode == NamespaceMode::AUTO) {
		auto doc_prefixes = DetectDocumentPrefixes(xml_str);
		auto xpath_prefixes = DetectXPathPrefixes(xpath);

		std::set<std::string> all_prefixes;
		all_prefixes.insert(doc_prefixes.begin(), doc_prefixes.end());
		all_prefixes.insert(xpath_prefixes.begin(), xpath_prefixes.end());

		for (const auto &prefix : all_prefixes) {
			if (!DeclaresNamespacePrefix(xml_str, prefix)) {
				std::string uri = GetCommonNamespaceURI(prefix);
				if (uri.empty()) {
					uri = "urn:mock:" + prefix;
				}
				namespaces_to_inject[prefix] = uri;
			}
		}
	}

	// When explicit custom namespaces are provided, also inject them for undeclared prefixes
	if (ns_config.HasCustomNamespaces()) {
		for (const auto &ns : ns_config.custom_namespaces) {
			if (!DeclaresNamespacePrefix(xml_str, ns.first)) {
				namespaces_to_inject[ns.first] = ns.second;
			}
		}
	}

	if (!namespaces_to_inject.empty()) {
		effective_xml = InjectNamespaceDeclarations(xml_str, namespaces_to_inject);
	}

	XMLDocRAII xml_doc(effective_xml);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return "";
	}

	xml_doc.RegisterCustomNamespaces(ns_config.custom_namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	std::string fragment_xml;

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				xmlNodePtr copied_node = xmlCopyNode(node, 1);
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						if (!fragment_xml.empty()) {
							fragment_xml += "\n";
						}
						fragment_xml += node_xml;
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);

	if (!fragment_xml.empty()) {
		fragment_xml += "\n";
	}

	return fragment_xml;
}

std::vector<std::string> XMLUtils::ExtractXMLFragmentList(const std::string &xml_str, const std::string &xpath) {
	std::vector<std::string> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return results;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			// Create a temporary document for dumping this node
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				// Copy the node to avoid ownership issues
				xmlNodePtr copied_node = xmlCopyNode(node, 1); // 1 = recursive copy
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					// Dump the node as XML string
					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						// Remove XML declaration from individual nodes
						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							// Remove leading whitespace/newlines
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						// Remove trailing whitespace/newlines
						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						results.push_back(node_xml);
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return results;
}

std::vector<std::string> XMLUtils::ExtractXMLFragmentList(const std::string &xml_str, const std::string &xpath,
                                                          const case_insensitive_map_t<string> &namespaces) {
	std::vector<std::string> results;

	XMLDocRAII xml_doc(xml_str);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	xml_doc.RegisterCustomNamespaces(namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return results;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				xmlNodePtr copied_node = xmlCopyNode(node, 1);
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						results.push_back(node_xml);
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return results;
}

std::vector<std::string> XMLUtils::ExtractXMLFragmentList(const std::string &xml_str, const std::string &xpath,
                                                          const NamespaceConfig &ns_config) {
	std::vector<std::string> results;

	// Determine the effective XML to parse
	std::string effective_xml = xml_str;
	case_insensitive_map_t<string> namespaces_to_inject;

	// Handle AUTO mode: inject namespace declarations for undeclared prefixes
	if (ns_config.mode == NamespaceMode::AUTO) {
		auto doc_prefixes = DetectDocumentPrefixes(xml_str);
		auto xpath_prefixes = DetectXPathPrefixes(xpath);

		std::set<std::string> all_prefixes;
		all_prefixes.insert(doc_prefixes.begin(), doc_prefixes.end());
		all_prefixes.insert(xpath_prefixes.begin(), xpath_prefixes.end());

		for (const auto &prefix : all_prefixes) {
			if (!DeclaresNamespacePrefix(xml_str, prefix)) {
				std::string uri = GetCommonNamespaceURI(prefix);
				if (uri.empty()) {
					uri = "urn:mock:" + prefix;
				}
				namespaces_to_inject[prefix] = uri;
			}
		}
	}

	// When explicit custom namespaces are provided, also inject them for undeclared prefixes
	if (ns_config.HasCustomNamespaces()) {
		for (const auto &ns : ns_config.custom_namespaces) {
			if (!DeclaresNamespacePrefix(xml_str, ns.first)) {
				namespaces_to_inject[ns.first] = ns.second;
			}
		}
	}

	if (!namespaces_to_inject.empty()) {
		effective_xml = InjectNamespaceDeclarations(xml_str, namespaces_to_inject);
	}

	XMLDocRAII xml_doc(effective_xml);
	if (!xml_doc.IsValid() || !xml_doc.xpath_ctx) {
		return results;
	}

	xml_doc.RegisterCustomNamespaces(ns_config.custom_namespaces);

	xmlXPathObjectPtr xpath_obj = EvalXPathNodeSet(xml_doc.xpath_ctx, xpath);

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return results;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			XMLDocPtr temp_doc(xmlNewDoc(BAD_CAST "1.0"));
			if (temp_doc) {
				xmlNodePtr copied_node = xmlCopyNode(node, 1);
				if (copied_node) {
					xmlDocSetRootElement(temp_doc.get(), copied_node);

					xmlChar *node_str = nullptr;
					int size = 0;
					// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no
					// output-encoding handler (temp_doc has encoding=NULL), so libxml2
					// escapes every non-ASCII character to a numeric character reference
					// (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" explicitly keeps non-ASCII
					// literal, matching the read_xml reader and xml_extract_text. The
					// JSON->XML path already does this (see xmlDocDumpFormatMemoryEnc above).
					xmlDocDumpFormatMemoryEnc(temp_doc.get(), &node_str, &size, "UTF-8", 0);

					if (node_str) {
						XMLCharPtr node_ptr(node_str);
						std::string node_xml = std::string(reinterpret_cast<const char *>(node_ptr.get()));

						size_t xml_decl_end = node_xml.find("?>");
						if (xml_decl_end != std::string::npos) {
							node_xml = node_xml.substr(xml_decl_end + 2);
							node_xml.erase(0, node_xml.find_first_not_of(" \t\n\r"));
						}

						size_t end = node_xml.find_last_not_of(" \t\n\r");
						if (end != std::string::npos) {
							node_xml = node_xml.substr(0, end + 1);
						}

						results.push_back(node_xml);
					}
				}
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return results;
}

void XMLUtils::ValidateXMLElementName(const std::string &name) {
	// An embedded NUL would let the name validate as a truncated prefix (C-string APIs stop at the
	// NUL) while the full std::string still concatenates into markup, so reject it explicitly.
	// xmlValidateName(name, 0) accepts the XML Name production, including namespace-prefixed names
	// like "ns:item", and rejects anything containing '<', '>', '"', '/', whitespace, etc.
	if (name.find('\0') != std::string::npos ||
	    xmlValidateName(reinterpret_cast<const xmlChar *>(name.c_str()), 0) != 0) {
		throw InvalidInputException("Invalid XML element name '%s': cannot be used to construct XML output", name);
	}
}

std::string XMLUtils::ScalarToXML(const std::string &value, const std::string &node_name) {
	// Use RAII-safe libxml2 document creation
	XMLDocPtr doc(xmlNewDoc(BAD_CAST "1.0"));
	if (!doc) {
		return "<" + node_name + "></" + node_name + ">";
	}

	// Create root node
	xmlNodePtr root_node = xmlNewNode(nullptr, BAD_CAST node_name.c_str());
	if (!root_node) {
		return "<" + node_name + "></" + node_name + ">";
	}

	xmlDocSetRootElement(doc.get(), root_node);

	// Add text content (libxml2 handles XML escaping automatically)
	xmlNodePtr text_node = NewXMLTextNode(value);
	if (text_node) {
		xmlAddChild(root_node, text_node);
	}

	// Convert to string using RAII-safe memory management
	xmlChar *xml_string = nullptr;
	int size = 0;
	// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no output-encoding
	// handler (doc has encoding=NULL), so libxml2 escapes every non-ASCII character to a
	// numeric character reference (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" keeps non-ASCII
	// literal, matching the fragment serializers (xml_extract_*) and the read_xml reader.
	xmlDocDumpFormatMemoryEnc(doc.get(), &xml_string, &size, "UTF-8", 0);

	// Use XMLCharPtr for automatic cleanup
	XMLCharPtr xml_ptr(xml_string);

	if (xml_ptr) {
		return std::string(reinterpret_cast<const char *>(xml_ptr.get()));
	} else {
		return "<" + node_name + ">" + value + "</" + node_name + ">";
	}
}

// Write a string directly into the flat result vector. A string that is not valid UTF-8 goes
// through Value, which raises the error.
static void SetStringResult(Vector &result, idx_t i, const std::string &str) {
	if (!Value::StringIsValid(str.c_str(), str.size())) {
		result.SetValue(i, Value(str));
		return;
	}
	CompatFlatData<string_t>(result)[i] = StringVector::AddString(result, str);
	CompatFlatValidity(result).SetValid(i);
}

void XMLUtils::ConvertListToXML(Vector &input_vector, Vector &result, idx_t count, const std::string &node_name) {
	auto list_suffix = "_list";
	auto element_name = node_name;
	auto child_type = ListType::GetChildType(input_vector.GetType());

	for (idx_t i = 0; i < count; i++) {
		// Vector::GetValue handles FLAT, CONSTANT and DICTIONARY input vectors safely
		Value list_value = input_vector.GetValue(i);
		if (list_value.IsNull()) {
			// NULL in -> NULL out
			result.SetValue(i, Value(result.GetType()));
			continue;
		}

		XMLDocPtr doc(xmlNewDoc(BAD_CAST "1.0"));
		if (!doc) {
			result.SetValue(i, Value("<" + node_name + list_suffix + "></" + node_name + list_suffix + ">"));
			continue;
		}

		// Create root container element
		xmlNodePtr root_node = xmlNewNode(nullptr, BAD_CAST(node_name + list_suffix).c_str());
		xmlDocSetRootElement(doc.get(), root_node);

		// Process each list element
		for (const auto &child_value : ListValue::GetChildren(list_value)) {
			// Create element node for each list item
			xmlNodePtr item_node = xmlNewNode(nullptr, BAD_CAST element_name.c_str());
			xmlAddChild(root_node, item_node);

			// Convert the child value based on its type
			if (child_type.id() == LogicalTypeId::VARCHAR) {
				// Plain text content (NULL list elements stay as empty nodes)
				if (!child_value.IsNull()) {
					std::string child_str = StringValue::Get(child_value);
					xmlNodePtr text_node = NewXMLTextNode(child_str);
					if (text_node)
						xmlAddChild(item_node, text_node);
				}
			} else {
				// For other types, convert recursively
				xmlNodePtr child_node = ConvertValueToXMLNode(child_value, child_type, element_name, doc.get());
				if (child_node) {
					// Add the child node's children to the item node
					xmlNodePtr content = child_node->children;
					while (content) {
						xmlNodePtr next = content->next;
						xmlUnlinkNode(content);
						xmlAddChild(item_node, content);
						content = next;
					}
					// Free the wrapper node
					xmlFreeNode(child_node);
				}
			}
		}

		// Convert document to string
		xmlChar *xml_string = nullptr;
		int size = 0;
		// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no output-encoding
		// handler (doc has encoding=NULL), so libxml2 escapes every non-ASCII character to a
		// numeric character reference (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" keeps non-ASCII
		// literal, matching the fragment serializers (xml_extract_*) and the read_xml reader.
		xmlDocDumpFormatMemoryEnc(doc.get(), &xml_string, &size, "UTF-8", 0);

		XMLCharPtr xml_ptr(xml_string);
		std::string xml_result = xml_ptr ? std::string(reinterpret_cast<const char *>(xml_ptr.get()))
		                                 : "<" + node_name + list_suffix + "></" + node_name + list_suffix + ">";

		SetStringResult(result, i, xml_result);
	}
}

void XMLUtils::ConvertStructToXML(Vector &input_vector, Vector &result, idx_t count, const std::string &node_name) {
	auto struct_type = input_vector.GetType();
	auto &child_types = StructType::GetChildTypes(struct_type);

	for (idx_t i = 0; i < count; i++) {
		// Vector::GetValue handles FLAT, CONSTANT and DICTIONARY input vectors safely
		Value struct_value = input_vector.GetValue(i);
		if (struct_value.IsNull()) {
			// NULL in -> NULL out
			result.SetValue(i, Value(result.GetType()));
			continue;
		}
		auto &field_values = StructValue::GetChildren(struct_value);

		XMLDocPtr doc(xmlNewDoc(BAD_CAST "1.0"));
		if (!doc) {
			result.SetValue(i, Value("<" + node_name + "></" + node_name + ">"));
			continue;
		}

		// Create root element
		xmlNodePtr root_node = xmlNewNode(nullptr, BAD_CAST node_name.c_str());
		xmlDocSetRootElement(doc.get(), root_node);

		// Process each struct field
		for (idx_t field_idx = 0; field_idx < child_types.size(); field_idx++) {
			const std::string &field_name = CompatIdentifierName(child_types[field_idx].first);
			// STRUCT field names become element names; reject any that would inject markup.
			ValidateXMLElementName(field_name);
			auto &field_type = child_types[field_idx].second;

			// Create field element
			xmlNodePtr field_node = xmlNewNode(nullptr, BAD_CAST field_name.c_str());
			xmlAddChild(root_node, field_node);

			// Convert recursively using the node-based function
			auto &field_value = field_values[field_idx];
			if (!field_value.IsNull()) {
				xmlNodePtr child_node = ConvertValueToXMLNode(field_value, field_type, field_name, doc.get());
				if (child_node) {
					// Add the child node directly to the field node
					// Note: we need to add the *children* of the returned node, not the node itself
					// since ConvertValueToXMLNode already creates the named node
					xmlNodePtr content = child_node->children;
					while (content) {
						xmlNodePtr next = content->next;
						xmlUnlinkNode(content);
						xmlAddChild(field_node, content);
						content = next;
					}
					// Free the wrapper node
					xmlFreeNode(child_node);
				}
			} else {
				// For NULL values, field_node remains empty
			}
		}

		// Convert document to string
		xmlChar *xml_string = nullptr;
		int size = 0;
		// Serialize as literal UTF-8. Plain xmlDocDumpMemory() runs with no output-encoding
		// handler (doc has encoding=NULL), so libxml2 escapes every non-ASCII character to a
		// numeric character reference (e.g. 'ö' -> '&#xF6;'). Passing "UTF-8" keeps non-ASCII
		// literal, matching the fragment serializers (xml_extract_*) and the read_xml reader.
		xmlDocDumpFormatMemoryEnc(doc.get(), &xml_string, &size, "UTF-8", 0);

		XMLCharPtr xml_ptr(xml_string);
		std::string xml_result = xml_ptr ? std::string(reinterpret_cast<const char *>(xml_ptr.get()))
		                                 : "<" + node_name + "></" + node_name + ">";

		SetStringResult(result, i, xml_result);
	}
}

xmlNodePtr XMLUtils::ConvertValueToXMLNode(const Value &value, const LogicalType &type, const std::string &node_name,
                                           xmlDocPtr doc) {
	if (!doc) {
		return nullptr;
	}

	// Create the main node for this value
	xmlNodePtr node = xmlNewNode(nullptr, BAD_CAST node_name.c_str());
	if (!node) {
		return nullptr;
	}

	if (value.IsNull()) {
		// Empty node for NULL values
		return node;
	}

	// Handle type hierarchy similar to ValueToXMLFunction
	if (XMLTypes::IsXMLFragmentType(type)) {
		// XMLFragment → Insert verbatim as text
		std::string content = value.GetValue<string>();
		xmlNodePtr text_node = NewXMLTextNode(content);
		if (text_node)
			xmlAddChild(node, text_node);
		return node;
	} else if (XMLTypes::IsXMLType(type)) {
		// XML → Insert verbatim as text
		std::string content = value.GetValue<string>();
		xmlNodePtr text_node = NewXMLTextNode(content);
		if (text_node)
			xmlAddChild(node, text_node);
		return node;
	} else if (type.id() == LogicalTypeId::LIST) {
		// LIST → Create list structure with _list suffix
		// Change node name to include _list suffix
		xmlNodeSetName(node, BAD_CAST(node_name + "_list").c_str());

		auto child_type = ListType::GetChildType(type);
		auto list_value = ListValue::GetChildren(value);

		// Add each list element as a child node
		for (const auto &child_value : list_value) {
			xmlNodePtr child_node = ConvertValueToXMLNode(child_value, child_type, node_name, doc);
			if (child_node) {
				xmlAddChild(node, child_node);
			}
		}
		return node;
	} else if (type.id() == LogicalTypeId::STRUCT) {
		// STRUCT → Create struct with field names as tags
		auto struct_value = StructValue::GetChildren(value);
		auto &child_types = StructType::GetChildTypes(type);

		// Add each struct field as a child node
		for (size_t i = 0; i < child_types.size(); i++) {
			const std::string &field_name = CompatIdentifierName(child_types[i].first);
			// STRUCT field names become element names; reject any that would inject markup.
			ValidateXMLElementName(field_name);
			auto &field_type = child_types[i].second;
			auto &field_value = struct_value[i];

			xmlNodePtr field_node = ConvertValueToXMLNode(field_value, field_type, field_name, doc);
			if (field_node) {
				xmlAddChild(node, field_node);
			}
		}
		return node;
	} else {
		// Check if this is an explicit JSON type (has JSON alias)
		bool is_json_type = (type.id() == LogicalTypeId::VARCHAR && type.HasAlias() && type.GetAlias() == "JSON");

		if (is_json_type) {
			// JSON → Structural conversion
			// For now, treat as text - could be enhanced to parse JSON and create nodes
			std::string json_str = value.GetValue<string>();
			std::string xml_result = JSONToXML(json_str);

			// Parse the XML result and add child nodes.
			// Use xmlReadMemory with explicit safe flags instead of the deprecated xmlParseMemory
			// (which honors mutable libxml2 globals): forbid network and never substitute/fetch
			// external entities. See EnsureSecureParsing() for the class-level defense.
			XMLUtils::EnsureSecureParsing();
			xmlDocPtr temp_doc = xmlReadMemory(xml_result.c_str(), xml_result.length(), "internal.xml", nullptr,
			                                   XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
			if (temp_doc && xmlDocGetRootElement(temp_doc)) {
				xmlNodePtr temp_root = xmlDocGetRootElement(temp_doc);

				// Copy children from temp root to our node
				xmlNodePtr child = temp_root->children;
				while (child) {
					xmlNodePtr next = child->next;
					xmlUnlinkNode(child);
					xmlAddChild(node, child);
					child = next;
				}
				xmlFreeDoc(temp_doc);
			} else {
				// Fallback to text
				xmlNodePtr text_node = NewXMLTextNode(json_str);
				if (text_node)
					xmlAddChild(node, text_node);
			}
			return node;
		} else {
			// VARCHAR/Other → String content
			std::string value_str;
			if (type.id() == LogicalTypeId::VARCHAR) {
				value_str = value.GetValue<string>();
			} else {
				value_str = value.ToString();
			}

			// Check if input is already valid XML
			if (type.id() == LogicalTypeId::VARCHAR && IsValidXML(value_str)) {
				// Parse and add as child nodes. Explicit safe flags (see above): no network,
				// no external entity substitution/fetch.
				XMLUtils::EnsureSecureParsing();
				xmlDocPtr temp_doc = xmlReadMemory(value_str.c_str(), value_str.length(), "internal.xml", nullptr,
				                                   XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET);
				if (temp_doc && xmlDocGetRootElement(temp_doc)) {
					xmlNodePtr temp_root = xmlDocGetRootElement(temp_doc);
					xmlNodePtr copied_node = xmlCopyNode(temp_root, 1);
					if (copied_node) {
						xmlAddChild(node, copied_node);
					}
					xmlFreeDoc(temp_doc);
				} else {
					// Fallback to text
					xmlNodePtr text_node = NewXMLTextNode(value_str);
					if (text_node)
						xmlAddChild(node, text_node);
				}
			} else {
				// Simple text content
				xmlNodePtr text_node = NewXMLTextNode(value_str);
				if (text_node)
					xmlAddChild(node, text_node);
			}
			return node;
		}
	}
}

// HTML-specific extraction functions
std::vector<HTMLLink> XMLUtils::ExtractHTMLLinks(const std::string &html_str) {
	std::vector<HTMLLink> links;

	XMLDocRAII html_doc(html_str, true); // Use HTML parser
	if (!html_doc.IsValid() || !html_doc.xpath_ctx) {
		return links;
	}

	// Find all <a> elements with href attributes
	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(html_doc.xpath_ctx, "//a[@href]");

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return links;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node && node->type == XML_ELEMENT_NODE) {
			HTMLLink link;

			// Get href attribute using RAII
			XMLCharPtr href(xmlGetProp(node, BAD_CAST "href"));
			if (href) {
				link.url = std::string(reinterpret_cast<const char *>(href.get()));
			}

			// Get title attribute using RAII
			XMLCharPtr title(xmlGetProp(node, BAD_CAST "title"));
			if (title) {
				link.title = std::string(reinterpret_cast<const char *>(title.get()));
			}

			// Get text content using RAII
			XMLCharPtr text(xmlNodeGetContent(node));
			if (text) {
				link.text = std::string(reinterpret_cast<const char *>(text.get()));
			}

			link.line_number = node->line;
			links.push_back(link);
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return links;
}

// Parses an img width/height attribute. The whole value, apart from surrounding whitespace, must
// be an integer: std::stoll alone accepts a prefix, which would read "50%" as 50 and "12.5" as 12.
static bool ParseHTMLDimension(const xmlChar *raw, int64_t &out) {
	if (!raw) {
		return false;
	}
	std::string value(reinterpret_cast<const char *>(raw));
	size_t consumed = 0;
	try {
		out = std::stoll(value, &consumed);
	} catch (...) {
		return false;
	}
	while (consumed < value.size() && std::isspace(static_cast<unsigned char>(value[consumed]))) {
		consumed++;
	}
	return consumed == value.size();
}

std::vector<HTMLImage> XMLUtils::ExtractHTMLImages(const std::string &html_str) {
	std::vector<HTMLImage> images;

	XMLDocRAII html_doc(html_str, true); // Use HTML parser
	if (!html_doc.IsValid() || !html_doc.xpath_ctx) {
		return images;
	}

	// Find all <img> elements
	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(html_doc.xpath_ctx, "//img");

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return images;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node && node->type == XML_ELEMENT_NODE) {
			HTMLImage image;

			// Get src attribute using RAII
			XMLCharPtr src(xmlGetProp(node, BAD_CAST "src"));
			if (src) {
				image.src = std::string(reinterpret_cast<const char *>(src.get()));
			}

			// Get alt attribute using RAII
			XMLCharPtr alt(xmlGetProp(node, BAD_CAST "alt"));
			if (alt) {
				image.alt_text = std::string(reinterpret_cast<const char *>(alt.get()));
			}

			// Get title attribute using RAII
			XMLCharPtr title(xmlGetProp(node, BAD_CAST "title"));
			if (title) {
				image.title = std::string(reinterpret_cast<const char *>(title.get()));
			}

			// width/height stay unset (NULL) when absent or not an integer, e.g. "auto", "50%", "12.5"
			XMLCharPtr width(xmlGetProp(node, BAD_CAST "width"));
			image.has_width = ParseHTMLDimension(width.get(), image.width);

			XMLCharPtr height(xmlGetProp(node, BAD_CAST "height"));
			image.has_height = ParseHTMLDimension(height.get(), image.height);

			image.line_number = node->line;
			images.push_back(image);
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return images;
}

// Ancestor depths inside an HTML table while walking its descendants in document order.
struct HTMLTableScope {
	int thead = 0;
	int tbody = 0;
	int tfoot = 0;
	int first_tr = 0;
};

// Matches an unprefixed XPath name test, which in libxml2 also requires a null namespace.
static bool IsHTMLElement(xmlNodePtr node, const char *name) {
	return node->type == XML_ELEMENT_NODE && node->ns == nullptr && xmlStrEqual(node->name, BAD_CAST name);
}

static bool HasHTMLChild(xmlNodePtr node, const char *name) {
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (IsHTMLElement(child, name)) {
			return true;
		}
	}
	return false;
}

static bool IsFirstHTMLRow(xmlNodePtr tr) {
	for (xmlNodePtr sib = tr->prev; sib; sib = sib->prev) {
		if (IsHTMLElement(sib, "tr")) {
			return false;
		}
	}
	return true;
}

// Visits every descendant of table in document order (the XPath descendant axis), passing the
// counts of thead/tbody/tfoot/first-row ancestors strictly between the table and the node.
template <class VISIT>
static void WalkHTMLTable(xmlNodePtr table, VISIT &&visit) {
	HTMLTableScope scope;
	auto adjust = [&](xmlNodePtr node, int delta) {
		if (node->type != XML_ELEMENT_NODE || node->ns != nullptr) {
			return;
		}
		if (IsHTMLElement(node, "thead")) {
			scope.thead += delta;
		} else if (IsHTMLElement(node, "tbody")) {
			scope.tbody += delta;
		} else if (IsHTMLElement(node, "tfoot")) {
			scope.tfoot += delta;
		} else if (IsHTMLElement(node, "tr") && IsFirstHTMLRow(node)) {
			scope.first_tr += delta;
		}
	};
	xmlNodePtr cur = table->children;
	while (cur) {
		visit(cur, scope);
		adjust(cur, 1);
		if (cur->type != XML_ENTITY_REF_NODE && cur->children) {
			cur = cur->children;
			continue;
		}
		while (cur) {
			adjust(cur, -1);
			if (cur->next) {
				cur = cur->next;
				break;
			}
			cur = cur->parent;
			if (cur == table) {
				cur = nullptr;
			}
		}
	}
}

static std::string HTMLNodeText(xmlNodePtr node) {
	XMLCharPtr text(xmlNodeGetContent(node));
	return text ? std::string(reinterpret_cast<const char *>(text.get())) : "";
}

// The text of `.//td` under a row, or `.//td | .//th` with th, in document order.
static std::vector<std::string> HTMLRowCells(xmlNodePtr row, bool include_th) {
	std::vector<std::string> cells;
	WalkHTMLTable(row, [&](xmlNodePtr node, const HTMLTableScope &) {
		if (IsHTMLElement(node, "td") || (include_th && IsHTMLElement(node, "th"))) {
			cells.push_back(HTMLNodeText(node));
		}
	});
	return cells;
}

std::vector<HTMLTable> XMLUtils::ExtractHTMLTables(const std::string &html_str) {
	std::vector<HTMLTable> tables;

	XMLDocRAII html_doc(html_str, true); // Use HTML parser
	if (!html_doc.IsValid() || !html_doc.xpath_ctx) {
		return tables;
	}

	// Find all <table> elements
	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(html_doc.xpath_ctx, "//table");

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return tables;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr table_node = xpath_obj->nodesetval->nodeTab[i];
		if (table_node && table_node->type == XML_ELEMENT_NODE) {
			HTMLTable table;
			table.line_number = table_node->line;

			// Header cells are `.//thead//th | .//tr[1]//th`, body rows `.//tr` outside `tfoot`, and footer rows
			// `.//tfoot//tr`. The walks evaluate these directly: libxml2 merges union operands pairwise, which is
			// quadratic in the row count of a large table.
			std::vector<xmlNodePtr> foot_rows;
			WalkHTMLTable(table_node, [&](xmlNodePtr node, const HTMLTableScope &scope) {
				if ((scope.thead > 0 || scope.first_tr > 0) && IsHTMLElement(node, "th")) {
					table.headers.push_back(HTMLNodeText(node));
				} else if (scope.tfoot > 0 && IsHTMLElement(node, "tr")) {
					foot_rows.push_back(node);
				}
			});

			// Extract data rows (all rows for tables without th headers)
			bool has_th_headers = !table.headers.empty();
			// tfoot rows are excluded here and collected separately below.
			bool table_in_tfoot = false;
			for (xmlNodePtr anc = table_node->parent; anc; anc = anc->parent) {
				if (IsHTMLElement(anc, "tfoot")) {
					table_in_tfoot = true;
					break;
				}
			}
			if (!table_in_tfoot) {
				WalkHTMLTable(table_node, [&](xmlNodePtr node, const HTMLTableScope &scope) {
					if (scope.tfoot > 0 || !IsHTMLElement(node, "tr")) {
						return;
					}
					if (!has_th_headers || scope.tbody > 0 || !HasHTMLChild(node, "th")) {
						auto row_data = HTMLRowCells(node, false);
						if (!row_data.empty()) {
							table.rows.push_back(std::move(row_data));
						}
					}
				});
			}

			for (xmlNodePtr row_node : foot_rows) {
				auto row_data = HTMLRowCells(row_node, true);
				if (!row_data.empty()) {
					table.footers.push_back(std::move(row_data));
				}
			}

			// Set table metadata
			table.num_columns = static_cast<int64_t>(table.headers.size());
			table.num_rows = static_cast<int64_t>(table.rows.size());

			// Only add table if it has content
			if (table.num_columns > 0 || table.num_rows > 0 || !table.footers.empty()) {
				tables.push_back(table);
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return tables;
}

std::string XMLUtils::ExtractHTMLText(const std::string &html_str, const std::string &selector) {
	XMLDocRAII html_doc(html_str, true); // Use HTML parser
	if (!html_doc.IsValid() || !html_doc.xpath_ctx) {
		return "";
	}

	std::string xpath = selector.empty() ? "//text()" : selector;

	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(html_doc.xpath_ctx, xpath);

	std::string text_content;
	if (XPathScalarString(xpath_obj, text_content)) {
		xmlXPathFreeObject(xpath_obj);
		return text_content;
	}

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			XMLCharPtr content(xmlNodeGetContent(node));
			if (content) {
				text_content += std::string(reinterpret_cast<const char *>(content.get()));
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return text_content;
}

std::string XMLUtils::ExtractHTMLTextByXPath(const std::string &html_str, const std::string &xpath) {
	XMLDocRAII html_doc(html_str, true); // Use HTML parser
	if (!html_doc.IsValid() || !html_doc.xpath_ctx) {
		return "";
	}

	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(html_doc.xpath_ctx, xpath);

	std::string text_content;
	if (XPathScalarString(xpath_obj, text_content)) {
		xmlXPathFreeObject(xpath_obj);
		return text_content;
	}

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return "";
	}

	// Return only the first match
	if (xpath_obj->nodesetval->nodeNr > 0) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[0];
		if (node) {
			XMLCharPtr content(xmlNodeGetContent(node));
			if (content) {
				text_content = std::string(reinterpret_cast<const char *>(content.get()));
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return text_content;
}

std::vector<std::string> XMLUtils::ExtractHTMLAllTextByXPath(const std::string &html_str, const std::string &xpath) {
	std::vector<std::string> results;

	XMLDocRAII html_doc(html_str, true); // Use HTML parser
	if (!html_doc.IsValid() || !html_doc.xpath_ctx) {
		return results;
	}

	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(html_doc.xpath_ctx, xpath);

	std::string scalar;
	if (XPathScalarString(xpath_obj, scalar)) {
		results.push_back(scalar);
		xmlXPathFreeObject(xpath_obj);
		return results;
	}

	if (!xpath_obj || !xpath_obj->nodesetval) {
		if (xpath_obj)
			xmlXPathFreeObject(xpath_obj);
		return results;
	}

	for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
		xmlNodePtr node = xpath_obj->nodesetval->nodeTab[i];
		if (node) {
			XMLCharPtr content(xmlNodeGetContent(node));
			if (content) {
				results.push_back(std::string(reinterpret_cast<const char *>(content.get())));
			}
		}
	}

	xmlXPathFreeObject(xpath_obj);
	return results;
}

// NOTE: Namespace overloads intentionally omitted for ExtractHTMLAllTextByXPath.
// HTML5 parsing (htmlReadMemory) doesn't support XML namespace declarations -
// prefixed elements like "svg:circle" are treated as literal names with colons.
// Users should use name()="prefix:element" XPath predicates for HTML content.

// Decode the entities in text with libxml2's HTML parser, wrapped in a minimal document. Each '<' goes in as "&lt;", so
// the parser sees only text and entities: a tag in the input stays as text, and the text after it is kept. False when
// the parse produced no body.
static bool DecodeHTMLEntities(const char *text, size_t len, std::string &out) {
	std::string wrapped = "<html><body>";
	wrapped.reserve(len + 32);
	for (size_t i = 0; i < len; i++) {
		if (text[i] == '<') {
			wrapped += "&lt;";
		} else {
			wrapped += text[i];
		}
	}
	wrapped += "</body></html>";

	// A depth or other limit error propagates
	XMLDocPtr doc = XMLUtils::ParseHTMLDocument(wrapped.data(), wrapped.size(), HTMLInputEncoding::DECODED_TEXT);
	if (!doc) {
		return false;
	}
	xmlNodePtr root = xmlDocGetRootElement(doc.get());
	if (!root) {
		return false;
	}
	for (xmlNodePtr child = root->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE && xmlStrcmp(child->name, BAD_CAST "body") == 0) {
			// Get content which has entities decoded (may be empty if content is empty - this is correct)
			XMLCharPtr content(xmlNodeGetContent(child));
			if (content) {
				out += reinterpret_cast<const char *>(content.get());
			}
			return true;
		}
	}
	return false;
}

std::string XMLUtils::HTMLUnescape(const std::string &html_str) {
	if (html_str.empty()) {
		return html_str;
	}

	// The input is one text node, and libxml2 rejects a text node over 10,000,000 bytes, so decode it in chunks. Even a
	// chunk of only '<' stays under the limit after escaping. A chunk ends just before an '&' when one is near its end,
	// so no entity is split, and never inside a UTF-8 character or a CR LF pair.
	const size_t chunk_size = 1000000;
	std::string result;
	result.reserve(html_str.size());
	size_t start = 0;
	while (start < html_str.size()) {
		size_t split = html_str.size();
		if (html_str.size() - start > chunk_size) {
			split = start + chunk_size;
			size_t amp = html_str.rfind('&', split);
			if (amp != std::string::npos && amp > start + chunk_size / 2) {
				split = amp;
			} else {
				while (split > start + 1 && ((static_cast<unsigned char>(html_str[split]) & 0xC0) == 0x80 ||
				                             (html_str[split - 1] == '\r' && html_str[split] == '\n'))) {
					split--;
				}
			}
		}
		if (!DecodeHTMLEntities(html_str.data() + start, split - start, result)) {
			// Only return original string if parsing failed (body not found)
			return html_str;
		}
		start = split;
	}
	return result;
}

std::string XMLUtils::HTMLEscape(const std::string &text) {
	// The set xmlEncodeSpecialChars encodes (&, <, >, " and CR, not '), over the whole string: that function stops at
	// the first NUL, which dropped everything after it. A NUL becomes U+FFFD, as an HTML parser reads it.
	std::string result;
	result.reserve(text.size());
	for (char c : text) {
		switch (c) {
		case '&':
			result += "&amp;";
			break;
		case '<':
			result += "&lt;";
			break;
		case '>':
			result += "&gt;";
			break;
		case '"':
			result += "&quot;";
			break;
		case '\r':
			result += "&#13;";
			break;
		case '\0':
			result += "\xEF\xBF\xBD";
			break;
		default:
			result += c;
		}
	}
	return result;
}

// ============================================================================
// XPath Prefix Detection and Transformation
// ============================================================================

std::set<std::string> DetectXPathPrefixes(const std::string &xpath) {
	std::set<std::string> prefixes;

	// XPath axes to exclude (these use :: not single :)
	static const std::set<std::string> xpath_axes = {
	    "ancestor",  "ancestor-or-self",  "attribute", "child",  "descendant", "descendant-or-self",
	    "following", "following-sibling", "namespace", "parent", "preceding",  "preceding-sibling",
	    "self"};

	// Finds `prefix:name` at the start or after one of / [ ( @ , |, where prefix is
	// [A-Za-z_][A-Za-z0-9._-]* and name starts with [A-Za-z_*] (so `axis::` never matches). Each
	// match consumes its name, and scanning resumes after it.
	auto is_name_start = [](char c) {
		return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
	};
	auto is_name_char = [&](char c) {
		return is_name_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '-';
	};
	auto is_delimiter = [](char c) {
		return c == '/' || c == '[' || c == '(' || c == '@' || c == ',' || c == '|';
	};

	const size_t n = xpath.size();
	size_t i = 0;
	while (i < n) {
		size_t name_start;
		if (i == 0 && is_name_start(xpath[0])) {
			name_start = 0;
		} else if (is_delimiter(xpath[i]) && i + 1 < n && is_name_start(xpath[i + 1])) {
			name_start = i + 1;
		} else {
			i++;
			continue;
		}
		size_t colon = name_start + 1;
		while (colon < n && is_name_char(xpath[colon])) {
			colon++;
		}
		if (colon + 1 < n && xpath[colon] == ':' && (is_name_start(xpath[colon + 1]) || xpath[colon + 1] == '*')) {
			std::string prefix = xpath.substr(name_start, colon - name_start);
			if (xpath_axes.find(prefix) == xpath_axes.end()) {
				prefixes.insert(std::move(prefix));
			}
			i = colon + 2;
			while (i < n && is_name_char(xpath[i])) {
				i++;
			}
			continue;
		}
		i++;
	}

	return prefixes;
}

// Index just past the first `terminator` at or after pos, skipping quoted text, or npos if there is none
static size_t SkipPastUnquoted(const std::string &xml_str, size_t pos, char terminator) {
	char quote = 0;
	for (; pos < xml_str.length(); pos++) {
		char c = xml_str[pos];
		if (quote) {
			if (c == quote) {
				quote = 0;
			}
		} else if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == terminator) {
			return pos + 1;
		}
	}
	return std::string::npos;
}

// Index just past the ']' that closes a DOCTYPE internal subset starting at pos, or npos if there is none. Quoted
// text, comments and processing instructions can hold ']'. Conditional sections are not allowed in an internal subset.
static size_t SkipInternalSubset(const std::string &xml_str, size_t pos) {
	while (pos < xml_str.length()) {
		char c = xml_str[pos];
		size_t end;
		if (c == '"' || c == '\'') {
			end = xml_str.find(c, pos + 1);
			pos = end == std::string::npos ? end : end + 1;
		} else if (xml_str.compare(pos, 4, "<!--") == 0) {
			end = xml_str.find("-->", pos + 4);
			pos = end == std::string::npos ? end : end + 3;
		} else if (xml_str.compare(pos, 2, "<?") == 0) {
			end = xml_str.find("?>", pos + 2);
			pos = end == std::string::npos ? end : end + 2;
		} else if (c == ']') {
			return pos + 1;
		} else {
			pos++;
		}
	}
	return std::string::npos;
}

// Whether pos is an attribute name inside a start tag. Text and attribute values can't hold a raw '<', so the tag, if
// any, starts at the last '<' before pos. pos is in it when no unquoted '>' comes between, and not inside quotes.
static bool IsInStartTag(const std::string &xml_str, size_t pos) {
	if (pos == 0 || !std::isspace(static_cast<unsigned char>(xml_str[pos - 1]))) {
		return false;
	}
	size_t open = xml_str.rfind('<', pos);
	if (open == std::string::npos || open + 1 >= pos) {
		return false;
	}
	// An element name starts with a letter, '_', ':' or a non-ASCII character. '/', '!' and '?' begin an end tag, a
	// comment or declaration, and a processing instruction.
	auto first = static_cast<unsigned char>(xml_str[open + 1]);
	if (!std::isalpha(first) && first != '_' && first != ':' && first < 0x80) {
		return false;
	}
	char quote = 0;
	for (size_t i = open + 1; i < pos; i++) {
		char c = xml_str[i];
		if (quote) {
			if (c == quote) {
				quote = 0;
			}
		} else if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == '>') {
			return false;
		}
	}
	return quote == 0;
}

bool DeclaresNamespacePrefix(const std::string &xml_str, const std::string &prefix) {
	// xmlns:prefix as an attribute name, then optional whitespace, then '=': XML allows whitespace around the '='.
	// The same text in content or an attribute value is not a declaration.
	std::string name = "xmlns:" + prefix;
	for (size_t pos = xml_str.find(name); pos != std::string::npos; pos = xml_str.find(name, pos + 1)) {
		if (!IsInStartTag(xml_str, pos)) {
			continue;
		}
		size_t after = pos + name.length();
		while (after < xml_str.length() && std::isspace(static_cast<unsigned char>(xml_str[after]))) {
			after++;
		}
		if (after < xml_str.length() && xml_str[after] == '=') {
			return true;
		}
	}
	return false;
}

// Inject namespace declarations into XML document for undeclared prefixes
// This modifies the root element to add xmlns:prefix="uri" declarations
// Example: <root><gml:pos>...</gml:pos></root> becomes
//          <root xmlns:gml="http://www.opengis.net/gml"><gml:pos>...</gml:pos></root>
std::string InjectNamespaceDeclarations(const std::string &xml_str,
                                        const case_insensitive_map_t<string> &namespaces_to_inject) {
	if (namespaces_to_inject.empty()) {
		return xml_str;
	}

	// Skip the prolog: whitespace, any number of processing instructions and comments, and a DOCTYPE
	size_t pos = 0;
	while (true) {
		while (pos < xml_str.length() && std::isspace(static_cast<unsigned char>(xml_str[pos]))) {
			pos++;
		}
		if (xml_str.compare(pos, 2, "<?") == 0) {
			size_t end = xml_str.find("?>", pos + 2);
			if (end == std::string::npos) {
				return xml_str;
			}
			pos = end + 2;
		} else if (xml_str.compare(pos, 4, "<!--") == 0) {
			size_t end = xml_str.find("-->", pos + 4);
			if (end == std::string::npos) {
				return xml_str;
			}
			pos = end + 3;
		} else if (xml_str.compare(pos, 2, "<!") == 0) {
			// DOCTYPE: an internal subset in [...] can hold '>' in its declarations and in quoted text
			size_t end = pos + 2;
			while (end < xml_str.length() && xml_str[end] != '[' && xml_str[end] != '>') {
				if (xml_str[end] == '"' || xml_str[end] == '\'') {
					end = xml_str.find(xml_str[end], end + 1);
					if (end == std::string::npos) {
						return xml_str;
					}
				}
				end++;
			}
			if (end < xml_str.length() && xml_str[end] == '[') {
				end = SkipInternalSubset(xml_str, end + 1);
				if (end == std::string::npos) {
					return xml_str;
				}
				end = SkipPastUnquoted(xml_str, end, '>');
			} else if (end < xml_str.length()) {
				end++;
			} else {
				end = std::string::npos;
			}
			if (end == std::string::npos) {
				return xml_str;
			}
			pos = end;
		} else {
			break;
		}
	}

	// Now we should be at the root element
	if (pos >= xml_str.length() || xml_str[pos] != '<') {
		return xml_str; // Can't find root element
	}

	// The root start tag ends at the first '>' outside a quoted attribute value. The declarations go before it, or
	// before the '/' of an empty-element tag.
	size_t tag_end = SkipPastUnquoted(xml_str, pos + 1, '>');
	if (tag_end == std::string::npos) {
		return xml_str;
	}
	size_t insert_pos = tag_end - 1;
	if (insert_pos > pos && xml_str[insert_pos - 1] == '/') {
		insert_pos--;
	}

	// Build the namespace declarations string
	std::string ns_declarations;
	for (const auto &ns : namespaces_to_inject) {
		ns_declarations += " xmlns:" + ns.first + "=\"" + ns.second + "\"";
	}

	// Insert the namespace declarations
	std::string result = xml_str.substr(0, insert_pos) + ns_declarations + xml_str.substr(insert_pos);
	return result;
}

// Get common namespace URI for a prefix (returns empty if not found)
std::string GetCommonNamespaceURI(const std::string &prefix) {
	static const case_insensitive_map_t<string> common_namespaces = {
	    // XML core namespaces
	    {"xml", "http://www.w3.org/XML/1998/namespace"},
	    {"xmlns", "http://www.w3.org/2000/xmlns/"},
	    // XML Schema
	    {"xsi", "http://www.w3.org/2001/XMLSchema-instance"},
	    {"xsd", "http://www.w3.org/2001/XMLSchema"},
	    {"xs", "http://www.w3.org/2001/XMLSchema"},
	    // Web standards
	    {"xhtml", "http://www.w3.org/1999/xhtml"},
	    {"svg", "http://www.w3.org/2000/svg"},
	    {"xlink", "http://www.w3.org/1999/xlink"},
	    {"mathml", "http://www.w3.org/1998/Math/MathML"},
	    // Syndication
	    {"atom", "http://www.w3.org/2005/Atom"},
	    {"rss", "http://purl.org/rss/1.0/"},
	    // Dublin Core
	    {"dc", "http://purl.org/dc/elements/1.1/"},
	    {"dcterms", "http://purl.org/dc/terms/"},
	    // Semantic Web / RDF
	    {"rdf", "http://www.w3.org/1999/02/22-rdf-syntax-ns#"},
	    {"rdfs", "http://www.w3.org/2000/01/rdf-schema#"},
	    {"owl", "http://www.w3.org/2002/07/owl#"},
	    {"skos", "http://www.w3.org/2004/02/skos/core#"},
	    {"foaf", "http://xmlns.com/foaf/0.1/"},
	    // Geospatial
	    {"gml", "http://www.opengis.net/gml"},
	    {"gml32", "http://www.opengis.net/gml/3.2"},
	    {"kml", "http://www.opengis.net/kml/2.2"},
	    {"gpx", "http://www.topografix.com/GPX/1/1"},
	    {"georss", "http://www.georss.org/georss"},
	    // SOAP / Web Services
	    {"soap", "http://schemas.xmlsoap.org/soap/envelope/"},
	    {"soap12", "http://www.w3.org/2003/05/soap-envelope"},
	    {"wsdl", "http://schemas.xmlsoap.org/wsdl/"},
	    // Office / Documents
	    {"office", "urn:oasis:names:tc:opendocument:xmlns:office:1.0"},
	    {"odt", "urn:oasis:names:tc:opendocument:xmlns:text:1.0"},
	    {"ods", "urn:oasis:names:tc:opendocument:xmlns:spreadsheet:1.0"},
	    // Other common namespaces
	    {"xslt", "http://www.w3.org/1999/XSL/Transform"},
	    {"exsl", "http://exslt.org/common"}};

	auto it = common_namespaces.find(prefix);
	if (it != common_namespaces.end()) {
		return it->second;
	}
	return "";
}

// Scan XML for prefixed names and return prefixes used in the document
std::set<std::string> DetectDocumentPrefixes(const std::string &xml_str) {
	std::set<std::string> prefixes;

	// Finds `<prefix:` (element) and `<whitespace>prefix:` (attribute), where prefix is
	// [A-Za-z_][A-Za-z0-9._-]*. This runs on every document in namespaces := 'auto', where a
	// std::regex scan dominated the query.
	auto is_name_start = [](char c) {
		return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
	};
	auto is_name_char = [&](char c) {
		return is_name_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '-';
	};
	auto is_space = [](char c) {
		return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
	};

	const size_t n = xml_str.size();
	size_t i = 0;
	while (i < n) {
		char c = xml_str[i];
		if ((c == '<' || is_space(c)) && i + 1 < n && is_name_start(xml_str[i + 1])) {
			size_t name_end = i + 2;
			while (name_end < n && is_name_char(xml_str[name_end])) {
				name_end++;
			}
			if (name_end < n && xml_str[name_end] == ':') {
				std::string prefix = xml_str.substr(i + 1, name_end - i - 1);
				if (prefix != "xmlns") {
					prefixes.insert(std::move(prefix));
				}
				i = name_end + 1;
				continue;
			}
		}
		i++;
	}

	return prefixes;
}

// ============================================================================
// Namespace Parameter Parsing
// ============================================================================

NamespaceConfig ParseNamespacesParam(const Value &param) {
	NamespaceConfig config;

	if (param.IsNull()) {
		// Default: STRICT mode
		config.mode = NamespaceMode::STRICT;
		return config;
	}

	auto &param_type = param.type();

	// Handle string mode specifiers: 'strict', 'ignore', 'auto'
	if (param_type.id() == LogicalTypeId::VARCHAR) {
		std::string mode_str = param.GetValue<string>();
		// Convert to lowercase for comparison
		std::transform(mode_str.begin(), mode_str.end(), mode_str.begin(), ::tolower);

		if (mode_str == "strict") {
			config.mode = NamespaceMode::STRICT;
		} else if (mode_str == "ignore") {
			config.mode = NamespaceMode::IGNORE;
		} else if (mode_str == "auto") {
			config.mode = NamespaceMode::AUTO;
		} else {
			throw InvalidInputException("Invalid namespace mode '%s'. Expected 'strict', 'ignore', 'auto', or a "
			                            "MAP/STRUCT of namespace mappings.",
			                            mode_str);
		}
		return config;
	}

	// Handle MAP(VARCHAR, VARCHAR) - canonical form
	// MAP is stored as LIST of STRUCT{key, value}
	if (param_type.id() == LogicalTypeId::MAP) {
		auto &children = MapValue::GetChildren(param);
		for (const auto &child : children) {
			if (!child.IsNull() && child.type().id() == LogicalTypeId::STRUCT) {
				auto &struct_children = StructValue::GetChildren(child);
				// MAP struct has 'key' at index 0 and 'value' at index 1
				if (struct_children.size() >= 2) {
					if (!struct_children[0].IsNull() && !struct_children[1].IsNull()) {
						std::string prefix = struct_children[0].ToString();
						std::string uri = struct_children[1].ToString();
						config.custom_namespaces[prefix] = uri;
					}
				}
			}
		}
		// When explicit mappings are provided, use STRICT mode by default
		config.mode = NamespaceMode::STRICT;
		return config;
	}

	// Handle LIST<STRUCT(prefix VARCHAR, uri VARCHAR)> - legacy form
	if (param_type.id() == LogicalTypeId::LIST) {
		auto &children = ListValue::GetChildren(param);
		for (const auto &child : children) {
			if (!child.IsNull() && child.type().id() == LogicalTypeId::STRUCT) {
				auto &struct_children = StructValue::GetChildren(child);
				// Expect struct with 'prefix' and 'uri' or similar fields
				if (struct_children.size() >= 2) {
					std::string prefix = struct_children[0].ToString();
					std::string uri = struct_children[1].ToString();
					config.custom_namespaces[prefix] = uri;
				}
			}
		}
		config.mode = NamespaceMode::STRICT;
		return config;
	}

	// Handle single STRUCT(prefix VARCHAR, uri VARCHAR) - convenience form
	if (param_type.id() == LogicalTypeId::STRUCT) {
		auto &struct_children = StructValue::GetChildren(param);
		if (struct_children.size() >= 2) {
			std::string prefix = struct_children[0].ToString();
			std::string uri = struct_children[1].ToString();
			config.custom_namespaces[prefix] = uri;
		}
		config.mode = NamespaceMode::STRICT;
		return config;
	}

	throw InvalidInputException("Invalid namespace parameter type. Expected 'strict', 'ignore', 'auto' (string), "
	                            "MAP(VARCHAR, VARCHAR), LIST<STRUCT>, or STRUCT.");
}

// Elements whose descendant text is whitespace-significant and must be preserved verbatim:
// raw-text elements (script, style) and preformatted elements (pre, textarea).
bool XMLUtils::IsWhitespacePreservingElement(const xmlChar *name) {
	if (!name) {
		return false;
	}
	std::string n(reinterpret_cast<const char *>(name));
	return StringUtil::CIEquals(n, "pre") || StringUtil::CIEquals(n, "textarea") || StringUtil::CIEquals(n, "script") ||
	       StringUtil::CIEquals(n, "style");
}

// Collapse each run of ASCII whitespace in TEXT nodes to a single space, recursively, operating
// on the parse tree before serialization. CDATA and comment nodes are left untouched, and text
// inside whitespace-preserving elements (pre/textarea/script/style) is left verbatim. Working on
// the tree (rather than the serialized string) means a literal '>' or '&' in raw content is never
// mistaken for a tag boundary, and libxml2 still handles escaping, CDATA wrapping and self-closing
// on dump. The rewrite is done in place because the collapsed text is never longer than the
// original, so no reallocation or entity round-trip is required. `is_space` tests single ASCII bytes,
// so UTF-8 continuation bytes are never misclassified as whitespace.
void XMLUtils::CollapseTextWhitespace(xmlNodePtr node, bool preserve, bool (*is_space)(char)) {
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			CollapseTextWhitespace(child, preserve || IsWhitespacePreservingElement(child->name), is_space);
		} else if (child->type == XML_TEXT_NODE && !preserve && child->content) {
			xmlChar *content = child->content;
			size_t w = 0;
			bool pending_space = false;
			for (size_t r = 0; content[r] != '\0'; r++) {
				if (is_space(static_cast<char>(content[r]))) {
					pending_space = true;
					continue;
				}
				if (pending_space) {
					// Keep a single separating space (significant between inline elements)
					content[w++] = ' ';
					pending_space = false;
				}
				content[w++] = content[r];
			}
			if (pending_space) {
				content[w++] = ' ';
			}
			content[w] = '\0';
		}
		// CDATA_SECTION_NODE, COMMENT_NODE, etc. are intentionally left untouched
	}
}

} // namespace duckdb
