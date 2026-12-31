#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "named_parameter_compat.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duck_block_functions.hpp"
#include "duck_block_types.hpp"
#include "duckdb_compat.hpp"
#include "file_batch_index.hpp"
#include "xml_file_io.hpp"
#include "xml_types.hpp"
#include "xml_utils.hpp"
#include "xml_in_memory_reader.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include <functional>
#include "utf8proc.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "yyjson.hpp"

#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <sstream>
#include <set>
#include <condition_variable>
#include <mutex>

namespace duckdb {

using namespace duckdb_yyjson;

// Forward declarations for helper functions
static std::string GetNodeTextContent(xmlNodePtr node);
static std::string GetNodeInnerHTML(xmlNodePtr node, xmlDocPtr doc);
static std::string GetNodeAttribute(xmlNodePtr node, const char *attr_name);

static std::string TableToJson(xmlNodePtr node);
static std::string GetCellText(xmlNodePtr cell, bool skip_tables = false);
// `sections` wraps the header row in <thead> and the rows in <tbody>. Without them a table nests one level shallower,
// and a reader still takes a first row of <th> cells as the header row.
// `caption` is the table's attributes['caption'] text (#274), written as <caption> first inside the table.
static std::string TableJsonToHtml(const std::string &json, const std::string &open_attrs = "", bool sections = true,
                                   const std::string &caption = "");
static std::string PandocTableToHtml(const std::string &json, const std::string &open_attrs = "",
                                     const std::string &caption = "");
static bool ContentContainsTags(const std::string &content);
static void ConsumeInlineChildren(const vector<Value> &blocks_list, size_t parent_idx,
                                  std::set<size_t> &consumed_indices, std::stringstream &html, int32_t parent_level);

// XPath query for frontmatter script blocks
static const char *FRONTMATTER_XPATH = "//script[@type='application/vnd.frontmatter+yaml']";

// True if nothing but whitespace precedes this node among its siblings -- i.e.
// it really is first in the document's block flow. duck_block spec v1.1 makes
// metadata's position follow the SOURCE: frontmatter that is first is emitted
// first. Whitespace text nodes are skipped because the HTML parser preserves
// the newlines between tags, and a source file that indents its markup would
// otherwise never qualify.
static bool IsFirstInFlow(xmlNodePtr node) {
	for (xmlNodePtr prev = node->prev; prev; prev = prev->prev) {
		if (prev->type == XML_ELEMENT_NODE) {
			return false;
		}
		if (prev->type == XML_TEXT_NODE && prev->content) {
			for (const xmlChar *c = prev->content; *c; ++c) {
				if (!isspace(*c)) {
					return false;
				}
			}
		}
	}
	return true;
}

// Helper to read a VARCHAR struct field, treating NULL as an empty string
static std::string GetVarcharField(const Value &val) {
	return val.IsNull() ? std::string() : val.GetValue<string>();
}

// True when the next non-NULL block is an inline deeper than parent_level: the
// same test ConsumeInlineChildren uses to start consuming.
static bool HasInlineChildren(const vector<Value> &blocks_list, size_t parent_idx, int32_t parent_level) {
	for (size_t i = parent_idx + 1; i < blocks_list.size(); i++) {
		if (blocks_list[i].IsNull()) {
			continue;
		}
		auto &next_struct = StructValue::GetChildren(blocks_list[i]);
		if (GetVarcharField(next_struct[DuckBlockTypes::KIND_IDX]) != DuckBlockTypes::KIND_INLINE) {
			return false;
		}
		Value lvl = next_struct[DuckBlockTypes::LEVEL_IDX];
		return !lvl.IsNull() && lvl.GetValue<int32_t>() > parent_level;
	}
	return false;
}

// Helper to extract attributes MAP into std::map
static std::map<std::string, std::string> ExtractAttributes(const Value &attrs_val) {
	std::map<std::string, std::string> attrs;
	if (!attrs_val.IsNull()) {
		auto &map_children = MapValue::GetChildren(attrs_val);
		for (auto &entry : map_children) {
			auto &entry_struct = StructValue::GetChildren(entry);
			// Skip entries with NULL key or value - treat the attribute as absent
			if (entry_struct[0].IsNull() || entry_struct[1].IsNull()) {
				continue;
			}
			std::string key = entry_struct[0].GetValue<string>();
			std::string value = entry_struct[1].GetValue<string>();
			attrs[key] = value;
		}
	}
	return attrs;
}

// Render inline element to HTML
static bool IsReservedAttr(const std::string &key);

// A key is written as an attribute name unescaped, since names have no escaping, so it may hold none of the characters
// that end or break a name in HTML's tokenizer. A key that could close the tag would let a block write any markup.
static bool IsSafeAttrName(const std::string &key) {
	if (key.empty()) {
		return false;
	}
	for (unsigned char c : key) {
		if (c <= 0x20 || c == 0x7F || c == '"' || c == '\'' || c == '>' || c == '<' || c == '/' || c == '=') {
			return false;
		}
	}
	return true;
}

// GitHub #142, writer half. Render the source attributes a block or inline
// carries back onto its open tag, so read-then-write no longer silently drops
// what the user's source had. Skips the vocabulary's semantic keys (never HTML
// attributes) and any key the calling site renders itself (href on <a>, src/alt
// on <img>, start on <ol>), so nothing is emitted twice. Canonical order --
// id, name, class, then the rest alphabetically -- because the writer's attrs
// are a std::map and source order is not recoverable from it. Empty when the
// element carries nothing renderable, so a bare element renders bare.
static std::string PassthroughAttrs(const std::map<std::string, std::string> &attrs,
                                    std::initializer_list<const char *> exclude = {}) {
	auto excluded = [&](const std::string &k) {
		for (auto e : exclude) {
			if (k == e) {
				return true;
			}
		}
		return false;
	};
	std::string out;
	std::vector<std::string> done;
	auto emit = [&](const std::string &k) {
		auto it = attrs.find(k);
		if (it == attrs.end() || it->second.empty() || IsReservedAttr(k) || excluded(k) || !IsSafeAttrName(k)) {
			return;
		}
		if (std::find(done.begin(), done.end(), k) != done.end()) {
			return;
		}
		out += " " + k + "=\"" + XMLUtils::HTMLEscape(it->second) + "\"";
		done.push_back(k);
	};
	emit("id");
	emit("name");
	emit("class");
	for (auto &kv : attrs) {
		emit(kv.first);
	}
	return out;
}

// Text inside <script> is not entity-decoded, so YAML stays as written, but "</script" in any case ends the element
// and "<!--" changes how the browser looks for that end. A backslash after the "<" breaks both and changes nothing
// else.
static std::string EscapeScriptData(const std::string &content) {
	std::string out;
	out.reserve(content.size());
	for (size_t i = 0; i < content.size(); i++) {
		out += content[i];
		if (content[i] != '<') {
			continue;
		}
		if (content.compare(i + 1, 3, "!--") == 0) {
			out += '\\';
		} else if (i + 8 <= content.size() && content[i + 1] == '/' &&
		           StringUtil::CIEquals(content.substr(i + 2, 6), "script")) {
			out += '\\';
		}
	}
	return out;
}

// The language in a code element's class: the leftmost "language-" or "lang-" followed by at least one name character.
// A scan, because std::regex recurses per character and a long class in untrusted HTML overflowed the stack.
static std::string LanguageFromClass(const std::string &cls) {
	static const std::string PREFIXES[] = {"language-", "lang-"};
	auto is_name_char = [](char c) {
		return StringUtil::CharacterIsAlphaNumeric(c) || c == '_' || c == '+' || c == '-';
	};
	for (size_t i = 0; i < cls.size(); i++) {
		for (const std::string &prefix : PREFIXES) {
			if (cls.compare(i, prefix.size(), prefix) != 0) {
				continue;
			}
			size_t start = i + prefix.size();
			size_t end = start;
			while (end < cls.size() && is_name_char(cls[end])) {
				end++;
			}
			if (end > start) {
				return cls.substr(start, end - start);
			}
		}
	}
	return std::string();
}

static std::string RenderInlineElementToHtml(const std::string &element_type, const std::string &content,
                                             const std::map<std::string, std::string> &attrs) {
	if (element_type == DuckBlockTypes::INLINE_TEXT) {
		return XMLUtils::HTMLEscape(content);
	} else if (element_type == DuckBlockTypes::INLINE_BOLD || element_type == "strong") {
		return "<strong" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</strong>";
	} else if (element_type == DuckBlockTypes::INLINE_ITALIC || element_type == "em" || element_type == "emphasis") {
		return "<em" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</em>";
	} else if (element_type == DuckBlockTypes::INLINE_CODE) {
		return "<code" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</code>";
	} else if (element_type == DuckBlockTypes::INLINE_LINK) {
		std::string href = attrs.count("href") ? attrs.at("href") : "";
		std::string title = attrs.count("title") ? attrs.at("title") : "";
		std::string result = "<a" + PassthroughAttrs(attrs, {"href", "title"});
		// An anchor (<a name=...>) has no href; rendering href="" would invent one.
		if (!href.empty()) {
			result += " href=\"" + XMLUtils::HTMLEscape(href) + "\"";
		}
		if (!title.empty()) {
			result += " title=\"" + XMLUtils::HTMLEscape(title) + "\"";
		}
		result += ">" + XMLUtils::HTMLEscape(content) + "</a>";
		return result;
	} else if (element_type == DuckBlockTypes::INLINE_IMAGE) {
		std::string src = attrs.count("src") ? attrs.at("src") : "";
		// content wins over attributes['alt'] when both are present and differ
		// (content is only ignored when it's empty). This is the OPPOSITE
		// precedence from the block-side TYPE_IMAGE branch below, which prefers
		// the attribute. That is a known inconsistency, not a decision -- see
		// the longer comment on TYPE_IMAGE for why it exists and why it is
		// invisible through webbed's own reader (which double-writes alt into
		// both fields, so the two can never disagree on a round trip). Pinned
		// by test/sql/duck_block_writer_contract.test using distinct values.
		std::string alt = content.empty() && attrs.count("alt") ? attrs.at("alt") : content;
		std::string title = attrs.count("title") ? attrs.at("title") : "";
		std::string result =
		    "<img" + PassthroughAttrs(attrs, {"src", "alt", "title"}) + " src=\"" + XMLUtils::HTMLEscape(src) + "\"";
		if (!alt.empty()) {
			result += " alt=\"" + XMLUtils::HTMLEscape(alt) + "\"";
		}
		if (!title.empty()) {
			result += " title=\"" + XMLUtils::HTMLEscape(title) + "\"";
		}
		result += ">";
		return result;
	} else if (element_type == DuckBlockTypes::INLINE_SPACE) {
		return " ";
	} else if (element_type == DuckBlockTypes::INLINE_SOFTBREAK) {
		return "\n";
	} else if (element_type == DuckBlockTypes::INLINE_LINEBREAK || element_type == "br") {
		return "<br>";
	} else if (element_type == DuckBlockTypes::INLINE_STRIKETHROUGH || element_type == "del") {
		return "<del" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</del>";
	} else if (element_type == DuckBlockTypes::INLINE_SUPERSCRIPT || element_type == "sup") {
		return "<sup" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</sup>";
	} else if (element_type == DuckBlockTypes::INLINE_SUBSCRIPT || element_type == "sub") {
		return "<sub" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</sub>";
	} else if (element_type == DuckBlockTypes::INLINE_UNDERLINE || element_type == "u") {
		return "<u" + PassthroughAttrs(attrs) + ">" + XMLUtils::HTMLEscape(content) + "</u>";
	} else if (element_type == DuckBlockTypes::INLINE_SMALLCAPS) {
		return "<span" + PassthroughAttrs(attrs) + " style=\"font-variant: small-caps\">" +
		       XMLUtils::HTMLEscape(content) + "</span>";
	} else if (element_type == DuckBlockTypes::INLINE_SPAN) {
		std::string result = "<span" + PassthroughAttrs(attrs);
		result += ">" + XMLUtils::HTMLEscape(content) + "</span>";
		return result;
	} else if (element_type == DuckBlockTypes::INLINE_RAW) {
		return content; // Pass through raw HTML
	}
	// Deliberately parallel to the block-side terminal fallback (see the
	// !element_type.empty() guard there): the fallback exists to preserve an
	// unmapped element's IDENTITY, because a NAMED type silently degrading to
	// text is unrecoverable on a round trip. An absent type name has no
	// identity to preserve -- wrapping it would emit data-duck-block-type="",
	// which conveys nothing while changing output for no reason. This is the
	// same rule already settled for the block side; duck_block_robustness.test
	// pins it in both directions, so keep the two guards from drifting apart.
	if (element_type.empty()) {
		return XMLUtils::HTMLEscape(content);
	}
	// source_type is carried when present.
	return "<span data-duck-block-type=\"" + XMLUtils::HTMLEscape(element_type) + "\"" +
	       (attrs.count(DuckBlockTypes::ATTR_SOURCE_TYPE)
	            ? " data-source-type=\"" + XMLUtils::HTMLEscape(attrs.at(DuckBlockTypes::ATTR_SOURCE_TYPE)) + "\""
	            : "") +
	       ">" + XMLUtils::HTMLEscape(content) + "</span>";
}

// A container's level bounds the render stack, since a container closes every open one at its level or deeper.
// Rendering a deeper one flat would change the nesting a reader sees. The writer refuses it instead. Shared between the
// block-level container stack and the inline-level one below.
static void CheckContainerLevel(int32_t level) {
	if (level > MAX_DUCK_BLOCK_CONTAINER_LEVEL) {
		throw InvalidInputException("duck_blocks_to_html: a container at level %d nests containers deeper than %d "
		                            "levels, the most an HTML document can hold",
		                            level, MAX_DUCK_BLOCK_CONTAINER_LEVEL);
	}
}

// An inline container currently open on the render stack, mirroring
// OpenContainer at the block level (defined further down with the rest of
// the block scope-stack machinery).
struct OpenInline {
	std::string close_tag;
	int32_t level;
};

// True for inline types that legitimately carry empty content with no
// children -- a <br>, a bare space/softbreak, or a void <img>. These must
// never be mistaken for containers just because their content is empty.
static bool IsVoidInlineType(const std::string &element_type) {
	return element_type == DuckBlockTypes::INLINE_LINEBREAK || element_type == "br" ||
	       element_type == DuckBlockTypes::INLINE_SPACE || element_type == DuckBlockTypes::INLINE_SOFTBREAK ||
	       element_type == DuckBlockTypes::INLINE_IMAGE;
}

// Render just the opening tag for an inline element being treated as a
// container. Kept in sync with RenderInlineElementToHtml's tag choices for
// the same element_type -- see RenderInlineCloseTag for the matching close.
static std::string RenderInlineOpenTag(const std::string &element_type,
                                       const std::map<std::string, std::string> &attrs) {
	if (element_type.empty()) {
		return "";
	} else if (element_type == DuckBlockTypes::INLINE_BOLD || element_type == "strong") {
		return "<strong" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_ITALIC || element_type == "em" || element_type == "emphasis") {
		return "<em" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_CODE) {
		return "<code" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_LINK) {
		std::string href = attrs.count("href") ? attrs.at("href") : "";
		std::string title = attrs.count("title") ? attrs.at("title") : "";
		std::string result = "<a" + PassthroughAttrs(attrs, {"href", "title"});
		// An anchor (<a name=...>) has no href; rendering href="" would invent one.
		if (!href.empty()) {
			result += " href=\"" + XMLUtils::HTMLEscape(href) + "\"";
		}
		if (!title.empty()) {
			result += " title=\"" + XMLUtils::HTMLEscape(title) + "\"";
		}
		result += ">";
		return result;
	} else if (element_type == DuckBlockTypes::INLINE_STRIKETHROUGH || element_type == "del") {
		return "<del" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_SUPERSCRIPT || element_type == "sup") {
		return "<sup" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_SUBSCRIPT || element_type == "sub") {
		return "<sub" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_UNDERLINE || element_type == "u") {
		return "<u" + PassthroughAttrs(attrs) + ">";
	} else if (element_type == DuckBlockTypes::INLINE_SMALLCAPS) {
		return "<span" + PassthroughAttrs(attrs) + " style=\"font-variant: small-caps\">";
	} else if (element_type == DuckBlockTypes::INLINE_SPAN) {
		std::string result = "<span" + PassthroughAttrs(attrs);
		result += ">";
		return result;
	} else if (element_type == DuckBlockTypes::INLINE_RAW) {
		return ""; // Raw HTML has no wrapper tag of its own.
	}
	// Unmapped/unknown type, mirroring RenderInlineElementToHtml's terminal
	// fallback so a container of an unrecognized type still preserves identity.
	return "<span data-duck-block-type=\"" + XMLUtils::HTMLEscape(element_type) + "\"" +
	       (attrs.count(DuckBlockTypes::ATTR_SOURCE_TYPE)
	            ? " data-source-type=\"" + XMLUtils::HTMLEscape(attrs.at(DuckBlockTypes::ATTR_SOURCE_TYPE)) + "\""
	            : "") +
	       ">";
}

// The closing counterpart to RenderInlineOpenTag -- must close whatever tag
// the open side opened for the same element_type.
static std::string RenderInlineCloseTag(const std::string &element_type) {
	if (element_type.empty() || element_type == DuckBlockTypes::INLINE_RAW) {
		return "";
	} else if (element_type == DuckBlockTypes::INLINE_BOLD || element_type == "strong") {
		return "</strong>";
	} else if (element_type == DuckBlockTypes::INLINE_ITALIC || element_type == "em" || element_type == "emphasis") {
		return "</em>";
	} else if (element_type == DuckBlockTypes::INLINE_CODE) {
		return "</code>";
	} else if (element_type == DuckBlockTypes::INLINE_LINK) {
		return "</a>";
	} else if (element_type == DuckBlockTypes::INLINE_STRIKETHROUGH || element_type == "del") {
		return "</del>";
	} else if (element_type == DuckBlockTypes::INLINE_SUPERSCRIPT || element_type == "sup") {
		return "</sup>";
	} else if (element_type == DuckBlockTypes::INLINE_SUBSCRIPT || element_type == "sub") {
		return "</sub>";
	} else if (element_type == DuckBlockTypes::INLINE_UNDERLINE || element_type == "u") {
		return "</u>";
	}
	// Smallcaps, span, and the unmapped fallback all open a bare <span ...>.
	return "</span>";
}

// Render the contiguous run of kind='inline' blocks following `parent_idx` as that
// block's inline children, marking each consumed so the main loop skips it.
// Stops at the first non-inline block, or an inline that is not strictly
// deeper than `parent_level`.
//
// Mirrors the block-level scope stack in DuckBlocksToHtmlFunction: an inline
// is a CONTAINER (its children are separate, deeper-level entries in the run)
// rather than a LEAF (its own content is everything it holds) purely
// structurally -- empty content plus a next-in-run inline at a strictly
// deeper level. That is the same convention html_to_duck_blocks documents for
// blocks, applied one level down. A container's open tag is emitted now, its
// close pushed onto a level-keyed stack, and closed when a later inline in
// the run arrives at or above that level (or the run ends) -- exactly the
// close-before-render / drain-at-end shape used for blocks.
//
// `parent_level` is the level of the block this run is being consumed for
// (its own `cur_level` in the caller). An inline must be STRICTLY deeper than
// that to belong to it -- an inline at the same level is a sibling, not a
// child, of the block it follows (e.g. loose trailing text after a
// paragraph inside a blockquote). Consuming it anyway mis-attributes it: it
// would render as if it were part of the preceding block's content instead
// of standing on its own. This must agree with the block-level scope
// stack's own pop rule (`open_containers.back().level >= cur_level`), or
// containment and inline consumption disagree about which blocks are whose.
static void ConsumeInlineChildren(const vector<Value> &blocks_list, size_t parent_idx,
                                  std::set<size_t> &consumed_indices, std::stringstream &html, int32_t parent_level) {
	vector<OpenInline> open_inlines;

	for (size_t next_idx = parent_idx + 1; next_idx < blocks_list.size(); next_idx++) {
		auto &next_block = blocks_list[next_idx];
		if (next_block.IsNull()) {
			continue;
		}
		auto &next_struct = StructValue::GetChildren(next_block);
		std::string next_kind = GetVarcharField(next_struct[DuckBlockTypes::KIND_IDX]);
		Value next_level_val = next_struct[DuckBlockTypes::LEVEL_IDX];

		if (next_kind != DuckBlockTypes::KIND_INLINE) {
			break;
		}
		if (next_level_val.IsNull() || next_level_val.GetValue<int32_t>() <= parent_level) {
			break;
		}
		int32_t next_level = next_level_val.GetValue<int32_t>();

		// Close every inline container whose scope this element has left.
		while (!open_inlines.empty() && open_inlines.back().level >= next_level) {
			html << open_inlines.back().close_tag;
			open_inlines.pop_back();
		}

		std::string next_type = GetVarcharField(next_struct[DuckBlockTypes::ELEMENT_TYPE_IDX]);
		std::string next_content = GetVarcharField(next_struct[DuckBlockTypes::CONTENT_IDX]);
		auto next_attrs = ExtractAttributes(next_struct[DuckBlockTypes::ATTRIBUTES_IDX]);

		consumed_indices.insert(next_idx);

		// Structural container test: empty content AND the next inline in the
		// run (skipping NULLs) is strictly deeper -- never for void leaves.
		bool is_container = false;
		if (next_content.empty() && !IsVoidInlineType(next_type)) {
			size_t peek_idx = next_idx + 1;
			while (peek_idx < blocks_list.size() && blocks_list[peek_idx].IsNull()) {
				peek_idx++;
			}
			if (peek_idx < blocks_list.size()) {
				auto &peek_struct = StructValue::GetChildren(blocks_list[peek_idx]);
				std::string peek_kind = GetVarcharField(peek_struct[DuckBlockTypes::KIND_IDX]);
				Value peek_level_val = peek_struct[DuckBlockTypes::LEVEL_IDX];
				if (peek_kind == DuckBlockTypes::KIND_INLINE && !peek_level_val.IsNull()) {
					is_container = peek_level_val.GetValue<int32_t>() > next_level;
				}
			}
		}

		if (is_container) {
			html << RenderInlineOpenTag(next_type, next_attrs);
			CheckContainerLevel(next_level);
			open_inlines.push_back({RenderInlineCloseTag(next_type), next_level});
		} else {
			html << RenderInlineElementToHtml(next_type, next_content, next_attrs);
		}
	}

	// Close anything still open at the end of the run, so output is always balanced.
	while (!open_inlines.empty()) {
		html << open_inlines.back().close_tag;
		open_inlines.pop_back();
	}
}

// True if `node` has at least one child that is an element (not just text),
// excluding non-content script/style/svg/template elements.
static bool HasElementChildren(xmlNodePtr node) {
	for (xmlNodePtr c = node->children; c; c = c->next) {
		if (c->type == XML_ELEMENT_NODE) {
			std::string tag = reinterpret_cast<const char *>(c->name);
			if (tag != "script" && tag != "style" && tag != "noscript" && tag != "template" && tag != "svg") {
				return true;
			}
		}
	}
	return false;
}

// Map an HTML inline tag to a duck_block inline element_type. Returns "" for
// tags that are not a known formatting wrapper.
static std::string InlineTypeForTag(const std::string &tag) {
	if (tag == "strong" || tag == "b")
		return DuckBlockTypes::INLINE_BOLD;
	if (tag == "em" || tag == "i")
		return DuckBlockTypes::INLINE_ITALIC;
	if (tag == "code")
		return DuckBlockTypes::INLINE_CODE;
	if (tag == "del" || tag == "s" || tag == "strike")
		return DuckBlockTypes::INLINE_STRIKETHROUGH;
	if (tag == "sup")
		return DuckBlockTypes::INLINE_SUPERSCRIPT;
	if (tag == "sub")
		return DuckBlockTypes::INLINE_SUBSCRIPT;
	if (tag == "u")
		return DuckBlockTypes::INLINE_UNDERLINE;
	if (tag == "a")
		return DuckBlockTypes::INLINE_LINK;
	if (tag == "span")
		return DuckBlockTypes::INLINE_SPAN;
	return "";
}

// Subtrees that carry no document content and must not be walked at all.
// HasElementChildren and the text accumulator already filter these; the block
// walk must agree with them.
static bool IsNonContentTag(const std::string &tag) {
	return tag == "script" || tag == "style" || tag == "noscript" || tag == "template" || tag == "svg";
}

// Containers that serialise their own contents to JSON. The walk does NOT
// recurse into these: their text is already in the JSON, so emitting the
// descendants as blocks too would duplicate it.
//
// <ul>/<ol> are NOT here: spec 6.x reads them as structural `list` +
// `list_item` blocks (see the "List" branch in WalkBlockNode below), not as
// an opaque JSON leaf. <dl> is NOT here either, for the same reason -- see
// the "Definition list" branch below. It migrated off this path (dl-as-
// definition-list migration); `deflist` stays declared in the vocabulary
// and the exporter still renders it for any other producer that emits it,
// but this reader no longer produces it.
static bool IsJsonLeafTag(const std::string &tag) {
	return tag == "table";
}

// Semantic sectioning containers. One block type, variant in attributes['role'],
// following the heading+heading_level and list+list_type convention rather than
// minting one type per variant. Returns "" for non-sectioning tags.
static std::string SectionRoleForTag(const std::string &tag) {
	if (tag == "section" || tag == "article" || tag == "aside" || tag == "nav" || tag == "header" || tag == "footer" ||
	    tag == "main") {
		return tag;
	}
	return "";
}

// Tags the walk emits a block for. Used to decide whether a container holds
// BLOCK children (recurse with WalkBlockNode) or only INLINE children (extract
// with ExtractInlineElements).
static bool IsBlockLevelTag(const std::string &tag) {
	if (tag.length() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6') {
		return true;
	}
	return tag == "p" || tag == "pre" || tag == "blockquote" || tag == "hr" || tag == "img" || tag == "figure" ||
	       tag == "figcaption" || tag == "summary" || tag == "details" || tag == "ul" || tag == "ol" || tag == "li" ||
	       tag == "dl" || tag == "dt" || tag == "dd" || IsJsonLeafTag(tag) || !SectionRoleForTag(tag).empty();
}

// BlockChildren caches its answer per node in xmlNode::_private, which libxml2 leaves to applications. Each level
// of a nested wrapper asks again, and each answer recurses through the whole subtree. Without the cache, a chain of
// wrappers costs depth times width. HtmlToDuckBlocks parses the document it walks and frees it on return.
// The values start at 1 because 0 means "not computed", and are ordered: the largest one found wins.
static constexpr uintptr_t BLOCKS_NONE = 1;
static constexpr uintptr_t BLOCKS_IMG_ONLY = 2;
static constexpr uintptr_t BLOCKS_OTHER = 3;

// Which BLOCK-level elements `node` has as children, ignoring non-content subtrees.
static uintptr_t BlockChildren(xmlNodePtr node) {
	if (node->_private) {
		return reinterpret_cast<uintptr_t>(node->_private);
	}
	uintptr_t found = BLOCKS_NONE;
	for (xmlNodePtr c = node->children; c && found != BLOCKS_OTHER; c = c->next) {
		if (c->type != XML_ELEMENT_NODE || !c->name) {
			continue;
		}
		std::string tag(reinterpret_cast<const char *>(c->name));
		if (IsNonContentTag(tag)) {
			continue;
		}
		// A transparent wrapper is walked through, so a block inside it counts
		// as a block child of this node.
		auto kind = tag == "img" ? BLOCKS_IMG_ONLY : IsBlockLevelTag(tag) ? BLOCKS_OTHER : BlockChildren(c);
		found = kind > found ? kind : found;
	}
	node->_private = reinterpret_cast<void *>(found);
	return found;
}

// True when `node` has at least one BLOCK-level element child. Distinct from
// HasElementChildren, which cannot tell a block child from an inline one -- a
// container holding only inlines must route to ExtractInlineElements or its
// formatting is dropped entirely.
static bool HasBlockChildren(xmlNodePtr node) {
	return BlockChildren(node) != BLOCKS_NONE;
}

// Attribute list for a single walked/extracted node. A vector, not a
// std::map: a few callers (section's role/id/class, div's id/class, and now
// inline img/a/span attributes) are tested on exact MAP display order, and
// std::map would silently re-sort those keys alphabetically. This preserves
// the insertion order below.
using OrderedAttrs = std::vector<std::pair<std::string, std::string>>;

// GitHub #142. Which SOURCE attributes are copied verbatim onto every element,
// block and inline, when present. Governs passthrough of the source's own
// attributes only; the semantic attributes the vocabulary defines (heading_level,
// list_type, role, key, ...) are set by the emit sites unconditionally and are
// not affected by this.
struct CaptureSpec {
	bool all = false;
	std::vector<std::string> keys;

	bool Wants(const std::string &key) const {
		if (all) {
			return true;
		}
		return std::find(keys.begin(), keys.end(), key) != keys.end();
	}
	// Identity (id, name) and references (href, src). class is deliberately not
	// here: on real-world HTML it is mostly framework noise, so it is opt-in via
	// the 'classes' preset or an explicit list.
	// Written as assignments rather than brace-init: this file builds as C++11,
	// where a struct with default member initialisers is not an aggregate.
	static CaptureSpec Default() {
		CaptureSpec s;
		s.keys = {"id", "name", "href", "src"};
		return s;
	}
	// #275: role and lang ride with class, so a selector or a language filter
	// reads them the same way on every block.
	static CaptureSpec Classes() {
		auto s = Default();
		s.keys.push_back("class");
		s.keys.push_back("role");
		s.keys.push_back("lang");
		return s;
	}
	static CaptureSpec All() {
		CaptureSpec s;
		s.all = true;
		return s;
	}
	static CaptureSpec None() {
		return CaptureSpec();
	}
};

// capture_attributes := 'default' | 'classes' | '*' | true | false | ['id', ...]
static CaptureSpec ParseCaptureSpec(const Value &v) {
	if (v.IsNull()) {
		return CaptureSpec::Default();
	}
	switch (v.type().id()) {
	case LogicalTypeId::BOOLEAN:
		return v.GetValue<bool>() ? CaptureSpec::All() : CaptureSpec::None();
	case LogicalTypeId::VARCHAR: {
		auto s = StringValue::Get(v);
		if (s == "*") {
			return CaptureSpec::All();
		}
		if (s == "default") {
			return CaptureSpec::Default();
		}
		if (s == "classes") {
			return CaptureSpec::Classes();
		}
		throw BinderException("capture_attributes: unknown preset '%s'. Use 'default', 'classes', '*', true, false, "
		                      "or a list such as ['id', 'name', 'class']",
		                      s);
	}
	case LogicalTypeId::LIST: {
		CaptureSpec spec;
		for (auto &item : ListValue::GetChildren(v)) {
			if (item.IsNull()) {
				throw BinderException("capture_attributes: list may not contain NULL");
			}
			spec.keys.push_back(StringValue::Get(item.DefaultCastAs(LogicalType::VARCHAR)));
		}
		return spec;
	}
	default:
		throw BinderException("capture_attributes must be a boolean, a preset name, or a list of attribute names");
	}
}

// Attribute keys the vocabulary gives a meaning to. Never copied from the
// source, in any capture mode: under '*' a document could otherwise forge the
// vocabulary's own semantics -- <section role="banner"> (ARIA) overwriting
// role=section. `language` is derived from a code block's class, not read from
// an attribute of that name, and is reserved for the same reason.
static bool IsReservedAttr(const std::string &key) {
	return key == DuckBlockTypes::ATTR_ROLE || key == DuckBlockTypes::ATTR_KEY ||
	       key == DuckBlockTypes::ATTR_HEADING_LEVEL || key == DuckBlockTypes::ATTR_LIST_TYPE ||
	       key == DuckBlockTypes::ATTR_SOURCE_TYPE || key == DuckBlockTypes::ATTR_PANDOC_AST ||
	       key == DuckBlockTypes::ATTR_ORDERED_LEGACY || key == "language";
}

// #275. Tags whose block the vocabulary gives a role: section (sectioning
// elements), list_item (li, dt, dd: term/definition) and caption (figcaption,
// summary). The writer picks the output tag from that role, so a source role
// there is never copied: <li role="term"> would otherwise export as <dt>. On
// every other element the source (ARIA) role passes like any attribute.
static bool TagCarriesVocabularyRole(const std::string &tag) {
	return tag == "li" || tag == "dt" || tag == "dd" || tag == "figcaption" || tag == "summary" ||
	       !SectionRoleForTag(tag).empty();
}

// Replace-or-append, so a key set by the passthrough copy and again by a
// type-specific site (href on <a>, src on <img>, start on <ol>) is stored once.
static void PutAttr(OrderedAttrs &attrs, const std::string &key, const std::string &value) {
	for (auto &kv : attrs) {
		if (kv.first == key) {
			kv.second = value;
			return;
		}
	}
	attrs.emplace_back(key, value);
}

// GitHub #275. The id a heading with no source id gets: pandoc's auto_identifiers
// rule (non-GFM), the rule every duck_blocks reader shares (duckdb_markdown#111,
// decided by Teague 2026-11-14), so section ids, links and anchors agree across
// readers. In pandoc's order:
//   1. lowercase, per code point, across Unicode (utf8proc's simple mapping);
//   2. keep letters (L*) and numbers (N*) of any script, '_', '-' and '.', as
//      Haskell's isAlphaNum; whitespace (Zs and \t..\r, as Haskell's isSpace)
//      separates words; everything else, combining marks included, is dropped;
//   3. join the words with '-' (a hyphen in the text stays: "a -- b" -> "a----b");
//   4. drop everything before the first letter ("3. Applications" -> "applications");
//   5. an empty result is "section".
// Readers do not de-duplicate. Invalid UTF-8 bytes are skipped.
static std::string HeadingSlug(const std::string &text) {
	std::string out;
	bool seen_letter = false;
	bool pending_sep = false;
	auto bytes = reinterpret_cast<const utf8proc_uint8_t *>(text.data());
	utf8proc_ssize_t len = static_cast<utf8proc_ssize_t>(text.size());
	for (utf8proc_ssize_t i = 0; i < len;) {
		utf8proc_int32_t cp = 0;
		utf8proc_ssize_t n = utf8proc_iterate(bytes + i, len - i, &cp);
		if (n <= 0) {
			i++;
			continue;
		}
		i += n;
		cp = utf8proc_tolower(cp);
		utf8proc_category_t cat = utf8proc_category(cp);
		if (cat == UTF8PROC_CATEGORY_ZS || (cp >= 0x09 && cp <= 0x0D)) {
			pending_sep = seen_letter;
			continue;
		}
		bool letter = cat >= UTF8PROC_CATEGORY_LU && cat <= UTF8PROC_CATEGORY_LO;
		bool number = cat >= UTF8PROC_CATEGORY_ND && cat <= UTF8PROC_CATEGORY_NO;
		if (!letter && !number && cp != '_' && cp != '-' && cp != '.') {
			continue;
		}
		if (!seen_letter) {
			if (!letter) {
				continue;
			}
			seen_letter = true;
		}
		if (pending_sep) {
			out += '-';
			pending_sep = false;
		}
		utf8proc_uint8_t buf[4];
		utf8proc_ssize_t w = utf8proc_encode_char(cp, buf);
		out.append(reinterpret_cast<const char *>(buf), static_cast<size_t>(w));
	}
	return out.empty() ? std::string("section") : out;
}

// Copy the source element's own attributes, in document order, per the spec.
// One call at each loop's single attrs declaration, for every element -- three
// sites that each remembered independently is how #142 happened.
static void CopySourceAttributes(xmlNodePtr node, OrderedAttrs &attrs, const CaptureSpec &spec) {
	if (!spec.all && spec.keys.empty()) {
		return;
	}
	for (xmlAttrPtr a = node->properties; a; a = a->next) {
		if (!a->name) {
			continue;
		}
		std::string key(reinterpret_cast<const char *>(a->name));
		if (!spec.Wants(key)) {
			continue;
		}
		// role is reserved only where the vocabulary sets it (#275).
		if (key == DuckBlockTypes::ATTR_ROLE) {
			if (node->name && TagCarriesVocabularyRole(reinterpret_cast<const char *>(node->name))) {
				continue;
			}
		} else if (IsReservedAttr(key)) {
			continue;
		}
		xmlChar *raw = xmlNodeListGetString(node->doc, a->children, 1);
		if (!raw) {
			continue;
		}
		std::string value(reinterpret_cast<const char *>(raw));
		xmlFree(raw);
		if (!value.empty()) {
			PutAttr(attrs, key, value);
		}
	}
}

// Forward declaration: ExtractInlineElementsRange recurses into a parent's
// full child list (e.g. a nested formatting wrapper) via this convenience
// form, defined just after it below.
static void ExtractInlineElements(xmlNodePtr parent_node, int32_t base_level, int32_t &element_order,
                                  const CaptureSpec &spec, DuckBlockSink &sink);

// Extract inline elements from an explicit sibling range [start, stop) as
// structured kind='inline' duck_blocks. Nested formatting (e.g. <b>x
// <i>y</i></b>) is preserved: a wrapper containing further elements is
// emitted with empty content (=> NULL) followed by its children at
// level+1; a wrapper containing only text becomes a leaf carrying that
// text. Appends each inline to `sink` as it is produced and advances
// element_order.
//
// Range-based rather than "all children of a parent" so WalkBlockNode can
// hand it a run of loose inline nodes (text plus inline elements) that sit
// among block siblings, not gathered under a dedicated inline parent.
static void ExtractInlineElementsRange(xmlNodePtr start, xmlNodePtr stop, int32_t base_level, int32_t &element_order,
                                       const CaptureSpec &spec, DuckBlockSink &sink) {
	for (xmlNodePtr child = start; child && child != stop; child = child->next) {
		if (child->type == XML_TEXT_NODE) {
			std::string text = reinterpret_cast<const char *>(child->content);
			if (!text.empty()) {
				OrderedAttrs attrs;
				sink.Append(DuckBlockTypes::CreateInline(DuckBlockTypes::INLINE_TEXT, text, Value::INTEGER(base_level),
				                                         DuckBlockTypes::ENCODING_TEXT, attrs, element_order++));
			}
			continue;
		}
		if (child->type != XML_ELEMENT_NODE) {
			continue;
		}

		std::string tag = reinterpret_cast<const char *>(child->name);
		// Ignore non-content elements that should not leak into text
		if (tag == "script" || tag == "style" || tag == "noscript" || tag == "template" || tag == "svg") {
			continue;
		}

		OrderedAttrs attrs;
		CopySourceAttributes(child, attrs, spec);

		// Void inline elements (no children to recurse).
		if (tag == "img") {
			std::string src = GetNodeAttribute(child, "src");
			std::string alt = GetNodeAttribute(child, "alt");
			std::string title = GetNodeAttribute(child, "title");
			// Insertion order (src, alt, title) mirrors the block-side <img>
			// handling in WalkBlockNode, so attribute order is a property of the
			// reader rather than of whether the image sits at block or inline level.
			if (!src.empty())
				PutAttr(attrs, "src", src);
			if (!alt.empty())
				PutAttr(attrs, "alt", alt);
			if (!title.empty())
				PutAttr(attrs, "title", title);
			sink.Append(DuckBlockTypes::CreateInline(DuckBlockTypes::INLINE_IMAGE, alt, Value::INTEGER(base_level),
			                                         DuckBlockTypes::ENCODING_TEXT, attrs, element_order++));
			continue;
		}
		if (tag == "br") {
			sink.Append(DuckBlockTypes::CreateInline(DuckBlockTypes::INLINE_LINEBREAK, "", Value::INTEGER(base_level),
			                                         DuckBlockTypes::ENCODING_TEXT, attrs, element_order++));
			continue;
		}

		// An unknown inline element with content and captured attributes becomes a span that keeps them.
		std::string etype = InlineTypeForTag(tag);
		if (etype.empty() && !attrs.empty() && child->children != nullptr) {
			etype = DuckBlockTypes::INLINE_SPAN;
		}
		if (!etype.empty()) {
			if (tag == "a") {
				std::string href = GetNodeAttribute(child, "href");
				if (!href.empty())
					PutAttr(attrs, "href", href);
				std::string title = GetNodeAttribute(child, "title");
				if (!title.empty())
					PutAttr(attrs, "title", title);
			}
			// (span's id/class copy lived here; CopySourceAttributes above covers it)
			if (HasElementChildren(child)) {
				// Container: empty content, then recurse children one level deeper.
				sink.Append(DuckBlockTypes::CreateInline(etype, "", Value::INTEGER(base_level),
				                                         DuckBlockTypes::ENCODING_TEXT, attrs, element_order++));
				ExtractInlineElements(child, base_level + 1, element_order, spec, sink);
			} else {
				// Leaf: carries its text content.
				sink.Append(DuckBlockTypes::CreateInline(etype, GetNodeTextContent(child), Value::INTEGER(base_level),
				                                         DuckBlockTypes::ENCODING_TEXT, attrs, element_order++));
			}
			continue;
		}

		// Unknown inline element without attributes: preserve any nested formatting by
		// recursing at the same level (the unknown wrapper is dropped); text-only becomes text.
		if (HasElementChildren(child)) {
			ExtractInlineElements(child, base_level, element_order, spec, sink);
		} else {
			std::string content = GetNodeTextContent(child);
			if (!content.empty()) {
				sink.Append(DuckBlockTypes::CreateInline(DuckBlockTypes::INLINE_TEXT, content,
				                                         Value::INTEGER(base_level), DuckBlockTypes::ENCODING_TEXT,
				                                         attrs, element_order++));
			}
		}
	}
}

// Convenience form of ExtractInlineElementsRange over ALL of a parent's
// children -- the common case; WalkBlockNode is the only caller that needs
// the explicit-range form above.
static void ExtractInlineElements(xmlNodePtr parent_node, int32_t base_level, int32_t &element_order,
                                  const CaptureSpec &spec, DuckBlockSink &sink) {
	ExtractInlineElementsRange(parent_node->children, nullptr, base_level, element_order, spec, sink);
}

// True when `node` is the start of a loose-inline run inside a container's
// child list: a text node carrying real (non-whitespace) content, or an
// element ExtractInlineElements already knows how to render as inline
// formatting (img/br, or a tag InlineTypeForTag recognizes -- b/strong,
// i/em, code, del/s/strike, sup, sub, u, a, span). WalkBlockNode uses this
// to batch such a run and hand it to ExtractInlineElementsRange instead of
// silently dropping it, as it did before this fix.
//
// Deliberately narrow: an element that is neither block-forming NOR a
// recognized inline tag (e.g. <form>, <button>, <label>, a custom element)
// does NOT start a run, even with no block descendants of its own. Such an
// element already falls to WalkBlockNode's transparent-recursion branch
// (see IsLooseInlineStart's non-use there below), which only ever searched
// for nested BLOCKS -- widening this to also harvest arbitrary elements'
// bare text would newly leak content like a <button>'s label into the
// document body.
static bool IsLooseInlineStart(xmlNodePtr node) {
	if (!node) {
		return false;
	}
	if (node->type == XML_TEXT_NODE) {
		std::string text = reinterpret_cast<const char *>(node->content);
		// Whitespace-only text between block siblings is pretty-printing, not
		// content -- e.g. the indentation between </h1> and <p> in a
		// hand-formatted file. Only a node carrying real text starts a run;
		// once a run has started, ExtractInlineElementsRange (which uses the
		// same emptiness check ExtractInlineElements always has) still emits
		// any whitespace-only text nodes that fall inside it verbatim.
		return text.find_first_not_of(" \t\n\r\f\v") != std::string::npos;
	}
	if (node->type != XML_ELEMENT_NODE || !node->name) {
		return false;
	}
	std::string tag(reinterpret_cast<const char *>(node->name));
	// A tag WalkBlockNode itself routes to a dedicated BLOCK below (headings,
	// <img> standing alone, etc.) keeps that meaning regardless of context --
	// this only widens what counts as loose INLINE content, it must never
	// steal a tag away from its existing block handling (<img> is both
	// IsBlockLevelTag and, via "br"/"img", something ExtractInlineElements
	// separately knows how to render inline -- WalkBlockNode's own dispatch
	// wins).
	if (IsBlockLevelTag(tag)) {
		return false;
	}
	bool recognized_inline = tag == "img" || tag == "br" || !InlineTypeForTag(tag).empty();
	if (!recognized_inline) {
		return false;
	}
	// A <span> carrying id/class is routed to the div/span-container branch
	// below instead -- it must reach that per-child dispatch, not be
	// intercepted here as plain inline formatting.
	if (tag == "span" && (!GetNodeAttribute(node, "id").empty() || !GetNodeAttribute(node, "class").empty())) {
		return false;
	}
	// A malformed document nesting a block inside an inline wrapper still
	// needs that block found by a transparent walk, not swallowed as text.
	return !HasBlockChildren(node);
}

// True for an <img>, alone or as the only content of wrappers (<a><img></a>). IsBlockLevelTag lists img because the
// walk emits a block for it, but a browser shows it inline, so it is not a boundary for the edge trim.
static bool IsImageOnly(xmlNodePtr node) {
	while (node && node->type == XML_ELEMENT_NODE) {
		if (xmlStrEqual(node->name, BAD_CAST "img")) {
			return true;
		}
		xmlNodePtr only = nullptr;
		for (xmlNodePtr c = node->children; c; c = c->next) {
			if (c->type == XML_COMMENT_NODE || xmlIsBlankNode(c)) {
				continue;
			}
			// <picture> holds <source> beside its <img>.
			if (!c->children && c->name && xmlStrEqual(c->name, BAD_CAST "source")) {
				continue;
			}
			if (only) {
				return false;
			}
			only = c;
		}
		node = only;
	}
	return false;
}

// True when the start (or, with `forward`, the end) of a loose inline run is a block boundary: past comments, blank
// text and non-content elements, the next thing is a block, or the run reaches the edge of a block parent. The run
// also stops at nodes that are not blocks (<span class>, <time>), where the word space is content.
static bool IsAtBlockBoundary(xmlNodePtr node, bool forward) {
	auto is_block = [](const std::string &tag) {
		return tag == "div" || tag == "body" || IsBlockLevelTag(tag);
	};
	while (true) {
		for (xmlNodePtr sib = forward ? node->next : node->prev; sib; sib = forward ? sib->next : sib->prev) {
			if (sib->type == XML_COMMENT_NODE || xmlIsBlankNode(sib)) {
				continue;
			}
			if (sib->type != XML_ELEMENT_NODE || !sib->name) {
				return false;
			}
			std::string tag(reinterpret_cast<const char *>(sib->name));
			if (!IsNonContentTag(tag)) {
				// An image is inline to a browser, so a wrapper is a boundary only for some other block inside it.
				return !IsImageOnly(sib) && (is_block(tag) || BlockChildren(sib) == BLOCKS_OTHER);
			}
		}
		node = node->parent;
		if (!node || node->type != XML_ELEMENT_NODE || is_block(reinterpret_cast<const char *>(node->name))) {
			return true;
		}
	}
}

// Drop the trailing space of a <p>'s last text (#319). The parser closes a <p> at a block child, so that text is the
// paragraph's own, not a loose run. Goes down through inline wrappers and past comments, but not into
// whitespace-preserving elements. A text node that was only the space is removed, and the check repeats.
static void TrimParagraphTrailingSpace(xmlNodePtr p) {
	while (true) {
		xmlNodePtr last = p;
		while (last->children && !XMLUtils::IsWhitespacePreservingElement(last->name)) {
			xmlNodePtr c = last->last;
			while (c && c->type == XML_COMMENT_NODE) {
				c = c->prev;
			}
			if (!c) {
				return;
			}
			last = c;
		}
		if (last->type != XML_TEXT_NODE || !last->content) {
			return;
		}
		auto len = strlen(reinterpret_cast<char *>(last->content));
		if (len == 0 || last->content[len - 1] != ' ') {
			return;
		}
		if (len > 1) {
			last->content[len - 1] = '\0';
			return;
		}
		// Only the space: remove the node, then the text before it may end in a space too.
		xmlUnlinkNode(last);
		xmlFreeNode(last);
	}
}

// Emit a container block, then recurse into its children one level deeper.
static void EmitContainerAndRecurse(xmlNodePtr node, const std::string &block_type, int32_t level, int32_t &order,
                                    DuckBlockSink &blocks, OrderedAttrs &attrs, const CaptureSpec &spec);
static void EmitContainerOrLeaf(xmlNodePtr node, const std::string &block_type, int32_t level, int32_t &order,
                                DuckBlockSink &blocks, OrderedAttrs &attrs, const CaptureSpec &spec);

// Walk `node`'s children depth-first, emitting blocks in document order.
//
// Traversal is OWNED here rather than delegated to an XPath node-set. That is
// the whole fix: a container decides whether to recurse, so a container and its
// descendants can never match independently (which produced duplicates) and an
// unmapped container can never be invisible while its descendants match alone
// (which produced losses).
//
// `detect_loose_inline` gates the loose-inline-run handling below. It is on
// for every ordinary call (a container's own children, or the top-level
// walk) but OFF for the recursive call the "Default: recurse transparently"
// branch makes into an unmapped element (<form>, <button>, a custom tag,
// ...). That branch exists solely to search for nested BLOCKS inside a
// wrapper with no document meaning of its own; it must not also start
// harvesting the wrapper's bare text as if it were prose -- e.g. a
// <button>Submit</button> inside a <form> must not leak "Submit" into the
// body. detect_loose_inline threads through recursive WalkBlockNode calls
// unchanged so it stays off for the whole unmapped subtree, not just its
// immediate children.
static void WalkBlockNode(xmlNodePtr node, int32_t level, int32_t &order, DuckBlockSink &blocks,
                          const CaptureSpec &spec, bool detect_loose_inline = true) {
	for (xmlNodePtr child = node->children; child; child = child->next) {
		// Loose inline content interleaved with block siblings -- bare text, or
		// an inline-only element -- has nowhere else to live (no container of
		// its own to carry it in `content`), so it is emitted in document
		// order at this level as its own `plain` block rather than dropped.
		// It stands as a sibling of the surrounding blocks (not a child of
		// one), which is why it is emitted here at `level` rather than
		// `level + 1`.
		//
		// A run that is exactly one bare text node carries that text directly
		// in `plain`'s own `content` -- the same single-text-child rule
		// EmitContainerOrLeaf applies to a real container. A run that mixes
		// in inline formatting (or is itself a formatting element) cannot: it
		// gets a `plain` container (NULL content) with its own inline
		// children at level + 1, exactly parallel to how `paragraph` and
		// `blockquote` hold mixed inline content.
		if (detect_loose_inline && IsLooseInlineStart(child)) {
			// A comment, <script> or <style> emits nothing, so it does not end the run: a split there would break a
			// word in two (React puts <!-- --> between text parts). The run still ends at its last inline node.
			xmlNodePtr run_end = child->next;
			// Without the skipped node, the spaces on its two sides would be one: drop the second.
			bool skipped = false;
			auto ends_in_space = [](xmlNodePtr n) {
				auto len = n->type == XML_TEXT_NODE ? xmlStrlen(n->content) : 0;
				return len > 0 && n->content[len - 1] == ' ';
			};
			bool space = ends_in_space(child);
			for (xmlNodePtr next = child->next; next; next = next->next) {
				if (skipped && space && next->type == XML_TEXT_NODE && next->content[0] == ' ') {
					memmove(next->content, next->content + 1, xmlStrlen(next->content));
				}
				if (next->type == XML_ELEMENT_NODE && IsLooseInlineStart(next)) {
					space = false;
				} else if (next->type == XML_TEXT_NODE && next->content[0]) {
					space = ends_in_space(next);
				}
				if (IsLooseInlineStart(next)) {
					run_end = next->next;
					skipped = false;
				} else if (next->type == XML_COMMENT_NODE ||
				           (next->type == XML_ELEMENT_NODE &&
				            IsNonContentTag(reinterpret_cast<const char *>(next->name)))) {
					skipped = true;
				} else if (!skipped || !xmlIsBlankNode(next)) {
					break;
				}
			}
			// A browser renders no space at a block boundary. The edge text can be inside inline wrappers, so go
			// down to it, but not into whitespace-preserving elements. The text is already collapsed, so each edge
			// holds at most one ' '.
			xmlNodePtr first = child;
			while (first->children && !XMLUtils::IsWhitespacePreservingElement(first->name)) {
				first = first->children;
			}
			xmlNodePtr run_last = run_end ? run_end->prev : node->last;
			xmlNodePtr last = run_last;
			while (last->last && !XMLUtils::IsWhitespacePreservingElement(last->name)) {
				last = last->last;
			}
			if (first->type == XML_TEXT_NODE && first->content[0] == ' ' && IsAtBlockBoundary(child, false)) {
				memmove(first->content, first->content + 1, strlen(reinterpret_cast<char *>(first->content)));
			}
			if (last->type == XML_TEXT_NODE && IsAtBlockBoundary(run_last, true)) {
				auto len = strlen(reinterpret_cast<char *>(last->content));
				if (len > 0 && last->content[len - 1] == ' ') {
					last->content[len - 1] = '\0';
				}
			}
			bool single_text_node = child->type == XML_TEXT_NODE && child->next == run_end;
			if (single_text_node) {
				blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_PLAIN, GetNodeTextContent(child),
				                                          Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT,
				                                          OrderedAttrs(), order++));
			} else {
				blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_PLAIN, "", Value::INTEGER(level),
				                                          DuckBlockTypes::ENCODING_TEXT, OrderedAttrs(), order++));
				ExtractInlineElementsRange(child, run_end, level + 1, order, spec, blocks);
			}
			if (!run_end) {
				break;
			}
			// Land back on the node just before run_end so the for-loop's own
			// `child = child->next` advances to run_end next iteration.
			child = run_end->prev;
			continue;
		}

		if (child->type != XML_ELEMENT_NODE || !child->name) {
			continue;
		}
		std::string tag(reinterpret_cast<const char *>(child->name));

		// Non-content subtrees are not walked at all.
		if (IsNonContentTag(tag)) {
			continue;
		}

		OrderedAttrs attrs;
		CopySourceAttributes(child, attrs, spec);

		// --- Headings ---------------------------------------------------
		if (tag.length() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6') {
			// #275: a heading the source gave no id gets the cross-reader slug. A source id
			// that capture left out is not replaced: the block would carry an id the source
			// never had.
			if (GetNodeAttribute(child, "id").empty()) {
				PutAttr(attrs, "id", HeadingSlug(GetNodeTextContent(child)));
			}
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_HEADING_LEVEL), std::string(1, tag[1]));
			if (HasElementChildren(child)) {
				// duck_blocks spec, "A heading may carry BOTH a flattened title and rich
				// children": content keeps the flattened title (section lookup and slugs
				// read it); the inline children beside it are authoritative.
				blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_HEADING, GetNodeTextContent(child),
				                                          Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT, attrs,
				                                          order++));
				ExtractInlineElements(child, level + 1, order, spec, blocks);
			} else {
				blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_HEADING, GetNodeTextContent(child),
				                                          Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT, attrs,
				                                          order++));
			}
			continue;
		}

		// --- Paragraph ---------------------------------------------------
		if (tag == "p") {
			if (IsAtBlockBoundary(child, true)) {
				TrimParagraphTrailingSpace(child);
			}
			if (HasElementChildren(child)) {
				blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_PARAGRAPH, "", Value::INTEGER(level),
				                                          DuckBlockTypes::ENCODING_TEXT, attrs, order++));
				ExtractInlineElements(child, level + 1, order, spec, blocks);
			} else {
				blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_PARAGRAPH, GetNodeTextContent(child),
				                                          Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT, attrs,
				                                          order++));
			}
			continue;
		}

		// --- Code --------------------------------------------------------
		if (tag == "pre") {
			// The language is on a <code> child's class, or on the <pre>'s when it has none, as the writer emits
			// at the depth limit.
			xmlNodePtr lang_node = child;
			for (xmlNodePtr c = child->children; c; c = c->next) {
				if (c->type == XML_ELEMENT_NODE && xmlStrcmp(c->name, BAD_CAST "code") == 0) {
					lang_node = c;
					break;
				}
			}
			std::string language = LanguageFromClass(GetNodeAttribute(lang_node, "class"));
			if (!language.empty()) {
				attrs.emplace_back("language", language);
			}
			blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_CODE, GetNodeTextContent(child),
			                                          Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT, attrs,
			                                          order++));
			continue;
		}

		// --- Blockquote: container when it holds blocks, leaf otherwise ---
		if (tag == "blockquote") {
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_BLOCKQUOTE, level, order, blocks, attrs, spec);
			continue;
		}

		// --- JSON-encoded leaves: NOT recursed ---------------------------
		if (IsJsonLeafTag(tag)) {
			// #274: the first <caption> is the table's title. A source attribute named caption
			// (possible under '*') is dropped, so it cannot stand in for one: the writer would
			// emit it as a <caption> element.
			attrs.erase(
			    std::remove_if(attrs.begin(), attrs.end(),
			                   [](const std::pair<std::string, std::string> &kv) { return kv.first == "caption"; }),
			    attrs.end());
			for (xmlNodePtr c = child->children; c; c = c->next) {
				if (c->type == XML_ELEMENT_NODE && c->name && xmlStrcmp(c->name, BAD_CAST "caption") == 0) {
					std::string caption = GetCellText(c, true);
					if (!caption.empty()) {
						PutAttr(attrs, "caption", caption);
					}
					break;
				}
			}
			std::string content = TableToJson(child);
			blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_TABLE, content, Value::INTEGER(level),
			                                          DuckBlockTypes::ENCODING_JSON, attrs, order++));
			continue;
		}

		// --- List: structural `list` + `list_item`, not a JSON leaf --------
		// spec 6.2 (see the 3.0 -> 4.0 changelog entry) makes list_type
		// canonical; attributes['ordered'] is emitted too, as the legacy alias
		// for consumers that predate list_type. <ol start="N"> carries that
		// start in attributes['start'] -- omitted entirely when the source
		// does not say, never defaulted.
		//
		// The list itself is always a container (never the single-text-child
		// leaf case): its children are list_items, which are block-level, so
		// EmitContainerAndRecurse is correct unconditionally here -- there is
		// no "list holds bare text" shape to collapse into `content`.
		if (tag == "ul" || tag == "ol") {
			bool is_ordered = (tag == "ol");
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_LIST_TYPE),
			                   is_ordered ? std::string(DuckBlockTypes::LIST_TYPE_ORDERED)
			                              : std::string(DuckBlockTypes::LIST_TYPE_BULLET));
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_ORDERED_LEGACY), is_ordered ? "true" : "false");
			if (is_ordered) {
				std::string start = GetNodeAttribute(child, "start");
				if (!start.empty()) {
					PutAttr(attrs, "start", start);
				}
			}
			EmitContainerAndRecurse(child, DuckBlockTypes::TYPE_LIST, level, order, blocks, attrs, spec);
			continue;
		}

		// --- List item: same content rule as every other container ---------
		// A lone text child carries it in `content` (Pandoc's tight Plain);
		// block children (e.g. a <p>, or a nested <ul>) are owned at level+1
		// (Pandoc's loose Para, or a nested list). Reuses EmitContainerOrLeaf
		// rather than writing a fourth copy of that decision.
		if (tag == "li") {
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_LIST_ITEM, level, order, blocks, attrs, spec);
			continue;
		}

		// --- Definition list: structural `list` with list_type='definition' -
		// dl-as-definition-list migration: <dl> supersedes the opaque `deflist`
		// JSON leaf (still declared in the vocabulary for other producers, see
		// IsJsonLeafTag above) with the same structural treatment <ul>/<ol> get.
		// `ordered` is NOT emitted here, unlike the bullet/ordered case above --
		// it is the legacy alias for bullet-vs-ordered only, and has no meaning
		// for a definition list.
		if (tag == "dl") {
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_LIST_TYPE),
			                   std::string(DuckBlockTypes::LIST_TYPE_DEFINITION));
			EmitContainerAndRecurse(child, DuckBlockTypes::TYPE_LIST, level, order, blocks, attrs, spec);
			continue;
		}

		// --- Definition term / definition: same content rule as <li> --------
		// <dt> -> list_item(role='term'); <dd> -> list_item(role='definition').
		// A lone text child carries it in `content` (Pandoc's tight Plain);
		// block children (e.g. a <p>) are owned at level+1 (Pandoc's loose
		// Para) -- reuses EmitContainerOrLeaf, the same helper <li> uses, rather
		// than writing another copy of that decision. Document order is
		// preserved regardless of whether a <dd> precedes any <dt> (malformed
		// but legal HTML): no reordering, no drop, no crash.
		if (tag == "dt" || tag == "dd") {
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_ROLE),
			                   tag == "dt" ? std::string(DuckBlockTypes::ROLE_TERM)
			                               : std::string(DuckBlockTypes::ROLE_DEFINITION));
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_LIST_ITEM, level, order, blocks, attrs, spec);
			continue;
		}

		// --- Horizontal rule ---------------------------------------------
		if (tag == "hr") {
			blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_HR, "", Value::INTEGER(level),
			                                          DuckBlockTypes::ENCODING_TEXT, attrs, order++));
			continue;
		}

		// --- Image --------------------------------------------------------
		if (tag == "img") {
			std::string src = GetNodeAttribute(child, "src");
			std::string alt = GetNodeAttribute(child, "alt");
			std::string title = GetNodeAttribute(child, "title");
			PutAttr(attrs, "src", src);
			std::string content;
			if (!alt.empty()) {
				PutAttr(attrs, "alt", alt);
				content = alt;
			}
			if (!title.empty()) {
				PutAttr(attrs, "title", title);
			}
			blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_IMAGE, content, Value::INTEGER(level),
			                                          DuckBlockTypes::ENCODING_TEXT, attrs, order++));
			continue;
		}

		// --- Figure and its caption ---------------------------------------
		if (tag == "figure") {
			// EmitContainerOrLeaf, not EmitContainerAndRecurse: a figure whose
			// only child is a lone text run (e.g. <figure>Some text</figure>)
			// must carry it in the figure's own `content` (single-text-child
			// rule), same as section/div/blockquote. A figure holding an <img>
			// still takes the container path because img is block-level, so
			// HasBlockChildren is true and EmitContainerOrLeaf recurses exactly
			// as EmitContainerAndRecurse always did.
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_FIGURE, level, order, blocks, attrs, spec);
			continue;
		}
		if (tag == "figcaption") {
			// An empty caption (no text, no element children) emits nothing: a
			// consumer is entitled to assume a caption block means a caption
			// exists.
			if (!HasElementChildren(child) && GetNodeTextContent(child).empty()) {
				continue;
			}
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_CAPTION, level, order, blocks, attrs, spec);
			continue;
		}

		// --- <summary>: the container's label, same role as <figcaption> ---
		// Maps to `caption` WITH attributes['role'] = 'summary'. <figcaption> is
		// not a permitted child of <details>, so the role is what lets the
		// exporter (CaptionTagForRole) emit <summary> instead.
		if (tag == "summary") {
			if (!HasElementChildren(child) && GetNodeTextContent(child).empty()) {
				continue;
			}
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_ROLE), "summary");
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_CAPTION, level, order, blocks, attrs, spec);
			continue;
		}

		// --- Semantic sectioning ------------------------------------------
		std::string role = SectionRoleForTag(tag);
		if (!role.empty()) {
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_ROLE), role);
			// EmitContainerOrLeaf, not EmitContainerAndRecurse: a sectioning
			// element whose only child is a lone text run must carry it in its
			// own `content` (single-text-child rule) rather than always
			// recursing into WalkBlockNode. HasBlockChildren containers still
			// take the same recurse path EmitContainerAndRecurse always did.
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_SECTION, level, order, blocks, attrs, spec);
			continue;
		}

		// --- <details>: semantic, but not a sectioning container -----------
		if (tag == "details") {
			attrs.emplace_back(std::string(DuckBlockTypes::ATTR_SOURCE_TYPE), tag);
			EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_GENERIC, level, order, blocks, attrs, spec);
			continue;
		}

		// --- <div>/<span> carrying id or class ------------------------------
		if (tag == "div" || tag == "span") {
			// Presence of id or class is the GATE for emitting a div at all (a
			// bare one is transparent); the copy itself already happened above.
			if (!GetNodeAttribute(child, "id").empty() || !GetNodeAttribute(child, "class").empty()) {
				// EmitContainerOrLeaf: a lone text child (e.g. <div id="d">Bare
				// text</div>) carries it in the div's own `content` instead of
				// unconditionally opening a container and recursing into a
				// same-level `plain` sibling.
				EmitContainerOrLeaf(child, DuckBlockTypes::TYPE_DIV, level, order, blocks, attrs, spec);
				continue;
			}
			// A bare <div>/<span> (no id, no class) stays transparent -- no
			// block of its own -- but unlike the wildcard unmapped-wrapper
			// fallback below, it is a known prose container: its loose text is
			// real document content, not UI chrome (contrast <button> inside
			// <form>, which must stay suppressed). detect_loose_inline stays ON
			// so that content surfaces as a `plain` at the parent's level
			// (WalkBlockNode's loose-inline-run handling above) instead of
			// being silently dropped.
			WalkBlockNode(child, level, order, blocks, spec, true);
			continue;
		}

		// --- Default: recurse transparently ---------------------------------
		// No block, no level increment. This preserves today's behaviour for
		// every unmapped container -- <form>, <fieldset>, <label>, custom
		// elements -- which would otherwise regress to zero blocks. Loose-inline
		// detection is OFF for this call: it exists only to find nested BLOCKS,
		// not to harvest the wrapper's own bare text (see WalkBlockNode's
		// detect_loose_inline doc comment).
		WalkBlockNode(child, level, order, blocks, spec, false);
	}
}

static void EmitContainerAndRecurse(xmlNodePtr node, const std::string &block_type, int32_t level, int32_t &order,
                                    DuckBlockSink &blocks, OrderedAttrs &attrs, const CaptureSpec &spec) {
	blocks.Append(DuckBlockTypes::CreateBlock(block_type, "", Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT,
	                                          attrs, order++));
	WalkBlockNode(node, level + 1, order, blocks, spec);
}

// Emit a container three ways, depending on what it actually holds:
//   block children  -> container, then recurse for blocks
//   inline children -> container, then extract inlines (NOT WalkBlockNode, which
//                      would transparently recurse past a <b> and emit nothing)
//   text only       -> a leaf carrying its text
static void EmitContainerOrLeaf(xmlNodePtr node, const std::string &block_type, int32_t level, int32_t &order,
                                DuckBlockSink &blocks, OrderedAttrs &attrs, const CaptureSpec &spec) {
	if (HasBlockChildren(node)) {
		EmitContainerAndRecurse(node, block_type, level, order, blocks, attrs, spec);
	} else if (HasElementChildren(node)) {
		blocks.Append(DuckBlockTypes::CreateBlock(block_type, "", Value::INTEGER(level), DuckBlockTypes::ENCODING_TEXT,
		                                          attrs, order++));
		ExtractInlineElements(node, level + 1, order, spec, blocks);
	} else {
		blocks.Append(DuckBlockTypes::CreateBlock(block_type, GetNodeTextContent(node), Value::INTEGER(level),
		                                          DuckBlockTypes::ENCODING_TEXT, attrs, order++));
	}
}

void WebbedDuckBlockFunctions::HtmlToDuckBlocks(const std::string &html_str, const CaptureSpec &spec,
                                                DuckBlockSink &sink, HTMLInputEncoding input) {
	if (html_str.empty()) {
		return;
	}
	XMLDocPtr doc = XMLUtils::ParseHTMLDocument(html_str.data(), html_str.size(), input);
	if (doc) {
		WalkHTMLDocument(doc.get(), spec, sink);
	}
}

// <meta name> values that tell a browser or a crawler how to handle the page, not what the document is. As
// metadata rows, a markdown writer put them in the front matter beside the title. HTML compares meta names
// without case.
static bool IsPresentationMetaName(const std::string &name) {
	static const char *const NAMES[] = {"viewport", "theme-color", "color-scheme", "format-detection",
	                                    "referrer", "robots",      "generator"};
	for (auto n : NAMES) {
		if (StringUtil::CIEquals(name, n)) {
			return true;
		}
	}
	return false;
}

void WebbedDuckBlockFunctions::WalkHTMLDocument(xmlDocPtr doc, const CaptureSpec &spec, DuckBlockSink &blocks) {
	// Source indentation is layout, not text: collapse each whitespace run to one space, as a browser renders
	// it, so text such as "\n      " never reaches a writer as an indented line. <pre>, <textarea> and the
	// frontmatter <script> keep theirs. Every caller owns `doc` and frees it after this walk.
	XMLUtils::CollapseTextWhitespace(reinterpret_cast<xmlNodePtr>(doc), false);

	XMLXPathContextPtr xpath_handle(xmlXPathNewContext(doc));
	if (!xpath_handle) {
		throw OutOfMemoryException("Could not allocate an XPath context for an HTML document");
	}
	xmlXPathContextPtr xpath_ctx = xpath_handle.get();

	int32_t block_order = 0;

	// Extract frontmatter script blocks' text now, but decide WHERE to emit each
	// by where it sits in the source. duck_block spec v1.1: frontmatter that is
	// first in the block flow is emitted first; a blob the source did not put at
	// the front is appended instead. An earlier revision of this reader appended
	// unconditionally, which was correct for <head> metadata and wrong for a
	// frontmatter <script> that opens the document.
	vector<std::string> leading_frontmatter;
	vector<std::string> trailing_frontmatter;

	// Collect <head> document metadata now, but emitted after the body walk --
	// not by the same rule as frontmatter above, which follows the source. <head>
	// is a sibling of <body>, so the source never positioned this metadata in the
	// block flow at all, and appending is what spec v1.1 says to do with it.
	// Scoped tightly to <title>
	// and <meta name=...content=...> -- <meta charset>, <meta http-equiv>, and
	// <meta property> are transport/presentation metadata, not document
	// metadata, and <link> carries no `content` to map at all; all are
	// silently skipped, not an error and not a best-effort mapping. So are
	// the presentation names in IsPresentationMetaName, such as viewport.
	//
	// Each field becomes kind='value', element_type='string' (VALUE_STRING),
	// level 1, attributes['key'] = field name, content = the value -- a
	// <title> is plain text, so 'string' carries it directly; there is no
	// duck_block_utils-side value/inlines construct for webbed to produce.
	vector<std::pair<std::string, std::string>> head_metadata_fields; // key, value; document order
	XMLXPathObjectPtr title_obj(EvalXPathChecked(xpath_ctx, "//head/title"));
	if (title_obj && title_obj->nodesetval) {
		for (int j = 0; j < title_obj->nodesetval->nodeNr; j++) {
			xmlNodePtr node = title_obj->nodesetval->nodeTab[j];
			if (!node) {
				continue;
			}
			head_metadata_fields.emplace_back("title", GetNodeTextContent(node));
		}
	}
	XMLXPathObjectPtr meta_obj(EvalXPathChecked(xpath_ctx, "//head/meta[@name and @content]"));
	if (meta_obj && meta_obj->nodesetval) {
		for (int j = 0; j < meta_obj->nodesetval->nodeNr; j++) {
			xmlNodePtr node = meta_obj->nodesetval->nodeTab[j];
			if (!node) {
				continue;
			}
			std::string name = GetNodeAttribute(node, "name");
			if (name.empty() || IsPresentationMetaName(name)) {
				continue;
			}
			head_metadata_fields.emplace_back(name, GetNodeAttribute(node, "content"));
		}
	}
	XMLXPathObjectPtr frontmatter_obj(EvalXPathChecked(xpath_ctx, FRONTMATTER_XPATH));
	if (frontmatter_obj && frontmatter_obj->nodesetval) {
		for (int j = 0; j < frontmatter_obj->nodesetval->nodeNr; j++) {
			xmlNodePtr node = frontmatter_obj->nodesetval->nodeTab[j];
			if (!node) {
				continue;
			}
			// Extract text content - preserve exactly for lossless round-trip
			std::string content = GetNodeTextContent(node);
			// Trim leading/trailing newlines that we add in doc_blocks_to_html
			if (!content.empty() && content.front() == '\n') {
				content.erase(0, 1);
			}
			if (!content.empty() && content.back() == '\n') {
				content.pop_back();
			}
			if (IsFirstInFlow(node)) {
				leading_frontmatter.push_back(std::move(content));
			} else {
				trailing_frontmatter.push_back(std::move(content));
			}
		}
	}
	frontmatter_obj.reset();

	// Walk the document tree. The <body> is synthesised by libxml2's HTML parser
	// even for bare fragments, so this reaches content in both cases.
	xmlNodePtr root = xmlDocGetRootElement(doc);
	xmlNodePtr body = nullptr;
	for (xmlNodePtr n = root ? root->children : nullptr; n; n = n->next) {
		if (n->type == XML_ELEMENT_NODE && n->name && xmlStrcmp(n->name, BAD_CAST "body") == 0) {
			body = n;
			break;
		}
	}
	// Source-positioned frontmatter goes ahead of the body, taking element_order 0.
	for (auto &content : leading_frontmatter) {
		std::map<std::string, std::string> attrs;
		attrs[DuckBlockTypes::ATTR_ROLE] = DuckBlockTypes::ROLE_FRONTMATTER;
		blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_METADATA, content, Value::INTEGER(1),
		                                          DuckBlockTypes::ENCODING_YAML, attrs, block_order++));
	}

	if (body) {
		WalkBlockNode(body, 1, block_order, blocks, spec);
	} else if (root) {
		WalkBlockNode(root, 1, block_order, blocks, spec);
	}

	// Now emit the metadata, AFTER the document's blocks, continuing
	// element_order from wherever the walk above left off.
	//
	// head_metadata_fields BEFORE trailing_frontmatter: <head> physically
	// precedes <body> (where a frontmatter <script> lives) in the source
	// document, so this keeps the metadata's own emission order matching the
	// source's -- an arbitrary choice between two orderings the spec does not
	// itself distinguish (both are appended), made for that reason rather than
	// left to whichever loop happened to run first.
	for (auto &field : head_metadata_fields) {
		std::map<std::string, std::string> attrs;
		attrs[DuckBlockTypes::ATTR_KEY] = field.first;
		child_list_t<Value> struct_values;
		struct_values.push_back(make_pair("kind", Value(DuckBlockTypes::KIND_VALUE)));
		struct_values.push_back(make_pair("element_type", Value(DuckBlockTypes::VALUE_STRING)));
		struct_values.push_back(
		    make_pair("content", field.second.empty() ? Value(LogicalType::VARCHAR) : Value(field.second)));
		struct_values.push_back(make_pair("level", Value::INTEGER(1)));
		struct_values.push_back(make_pair("encoding", Value(DuckBlockTypes::ENCODING_TEXT)));
		struct_values.push_back(make_pair("attributes", DuckBlockTypes::CreateAttributesMap(attrs)));
		struct_values.push_back(make_pair("element_order", Value(block_order++)));
		blocks.Append(Value::STRUCT(std::move(struct_values)));
	}

	for (auto &content : trailing_frontmatter) {
		// ROLE_TAILMATTER, not ROLE_FRONTMATTER: both are POSITIONAL claims, and
		// this blob makes the opposite one -- it follows every top-level body
		// block rather than preceding it. Claiming 'frontmatter' here would be
		// false and trips the frontmatter_not_first conformance rule.
		//
		// Not no-role either, though that is also never false: an absent role is
		// reserved for metadata the source did not position at all (<head>
		// title/meta, which sits in a sibling of <body>). Using it here would
		// make a blob the author deliberately put last indistinguishable from
		// one the format supplied.
		std::map<std::string, std::string> attrs;
		attrs[DuckBlockTypes::ATTR_ROLE] = DuckBlockTypes::ROLE_TAILMATTER;
		blocks.Append(DuckBlockTypes::CreateBlock(DuckBlockTypes::TYPE_METADATA, content, Value::INTEGER(1),
		                                          DuckBlockTypes::ENCODING_YAML, attrs, block_order++));
	}
}

// Bind data for html_to_duck_blocks(html, capture_attributes := ...).
struct HtmlToDuckBlocksBindData : public FunctionData {
	CaptureSpec spec;

	explicit HtmlToDuckBlocksBindData(CaptureSpec s) : spec(std::move(s)) {
	}
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<HtmlToDuckBlocksBindData>(spec);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &o = other_p.Cast<HtmlToDuckBlocksBindData>();
		return spec.all == o.spec.all && spec.keys == o.spec.keys;
	}
};

// Named parameters on a scalar: same mechanism as xml_to_json -- varargs ANY,
// each extra argument must be aliased and constant.
static unique_ptr<FunctionData> HtmlToDuckBlocksBind(DUCKDB_SCALAR_BIND_PARAMS) {
	auto &bind_args = DUCKDB_SCALAR_BIND_ARGS;
	auto &bind_ctx = DUCKDB_SCALAR_BIND_CONTEXT;
	CaptureSpec spec = CaptureSpec::Default();
	for (idx_t i = 1; i < bind_args.size(); i++) {
		auto &arg = bind_args[i];
		std::string name = CompatIdentifierName(arg->GetAlias());
		if (name.empty()) {
			throw BinderException("html_to_duck_blocks: arguments after the first must be named, e.g. "
			                      "capture_attributes := ['id', 'class']");
		}
		if (arg->HasParameter()) {
			throw ParameterNotResolvedException();
		}
		if (!arg->IsFoldable()) {
			throw BinderException("Parameter '%s' must be a constant value", name);
		}
		Value v = ExpressionExecutor::EvaluateScalar(bind_ctx, *arg);
		if (name == "capture_attributes") {
			spec = ParseCaptureSpec(v);
		} else {
			throw BinderException("Unknown parameter '%s' for html_to_duck_blocks", name);
		}
	}
	return make_uniq<HtmlToDuckBlocksBindData>(std::move(spec));
}

void WebbedDuckBlockFunctions::HtmlToDuckBlocksFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	CaptureSpec spec = CaptureSpec::Default();
#ifdef DUCKDB_HAS_NEW_VECTOR_HEADERS
	auto &bind_info = func_expr.BindInfo();
#else
	auto &bind_info = func_expr.bind_info;
#endif
	if (bind_info) {
		spec = bind_info->Cast<HtmlToDuckBlocksBindData>().spec;
	}
	auto &html_vector = args.data[0];
	auto count = args.size();

	for (idx_t i = 0; i < count; i++) {
		auto html_value = html_vector.GetValue(i);

		if (html_value.IsNull()) {
			result.SetValue(i, Value::LIST(DuckBlockTypes::DuckBlockType(), vector<Value>()));
			continue;
		}

		std::string html_str = html_value.GetValue<string>();
		DuckBlockListSink sink;
		HtmlToDuckBlocks(html_str, spec, sink);
		result.SetValue(i, Value::LIST(DuckBlockTypes::DuckBlockType(), std::move(sink.blocks)));
	}
}

// A container currently open on the render stack.
struct OpenContainer {
	std::string close_tag;
	int32_t level;
};

// Structural depth, normalised. NULL or anything < 1 is treated as top level,
// matching the previous blockquote behaviour for NULL levels.
static int32_t EffectiveLevel(const Value &level_val) {
	if (level_val.IsNull()) {
		return 1;
	}
	int32_t lvl = level_val.GetValue<int32_t>();
	return lvl < 1 ? 1 : lvl;
}

// Map a section block's role to an output tag. The role comes from parsed HTML,
// so it is validated against a fixed enum rather than interpolated: an unchecked
// value would let a crafted document emit a tag it never contained.
static std::string SectionTagForRole(const std::string &role) {
	if (role == "section" || role == "article" || role == "aside" || role == "nav" || role == "header" ||
	    role == "footer" || role == "main") {
		return role;
	}
	return "div";
}

// A caption's role selects its tag. Validated against a fixed enum for the same
// reason as SectionTagForRole: role derives from parsed HTML, and interpolating
// it unchecked into a tag name would let a crafted document emit a tag it never
// contained. <figcaption> stays the default, so a caption with no role is
// unchanged.
static std::string CaptionTagForRole(const std::string &role) {
	if (role == "summary") {
		return "summary";
	}
	return "figcaption";
}

// Allowlist for generic's source_type, same discipline as SectionTagForRole.
// Returns "" when the type is not allowlisted, meaning "use the terminal fallback".
static std::string GenericTagForSourceType(const std::string &source_type) {
	if (source_type == "details") {
		return source_type;
	}
	return "";
}

// A list_item's role selects its tag inside a definition list. Validated
// against a fixed enum for the same reason as SectionTagForRole and
// CaptionTagForRole: role derives from parsed HTML, and interpolating it
// unchecked into a tag name would let a crafted document emit a tag it never
// contained. An unrecognised role (or none, the ordinary case) falls back to
// <li>, today's behaviour.
static std::string ListItemTagForRole(const std::string &role) {
	if (role == DuckBlockTypes::ROLE_TERM) {
		return "dt";
	}
	if (role == DuckBlockTypes::ROLE_DEFINITION) {
		return "dd";
	}
	return "li";
}

// Mark every block after start_idx whose level is deeper than start_level as consumed, up to the first block back at
// or above start_level.
static void SkipLevelScope(const vector<Value> &blocks_list, size_t start_idx, int32_t start_level,
                           std::set<size_t> &consumed_indices) {
	for (size_t scope_idx = start_idx + 1; scope_idx < blocks_list.size(); scope_idx++) {
		auto &scope_block = blocks_list[scope_idx];
		if (scope_block.IsNull()) {
			consumed_indices.insert(scope_idx);
			continue;
		}
		auto &scope_struct = StructValue::GetChildren(scope_block);
		int32_t scope_level = EffectiveLevel(scope_struct[DuckBlockTypes::LEVEL_IDX]);
		if (scope_level <= start_level) {
			break;
		}
		consumed_indices.insert(scope_idx);
	}
}

// panduck's attributes['source_type'] for a footnote body div (duckdb_panduck#176).
static constexpr const char *SOURCE_TYPE_FOOTNOTE = "footnote";

// The non-empty ids of the inline notes in one document. A footnote body div with one of these ids is not printed
// (#272).
static std::set<std::string> InlineNoteIds(const vector<Value> &blocks_list) {
	std::set<std::string> ids;
	for (auto &block : blocks_list) {
		if (block.IsNull()) {
			continue;
		}
		auto &fields = StructValue::GetChildren(block);
		if (GetVarcharField(fields[DuckBlockTypes::KIND_IDX]) != DuckBlockTypes::KIND_INLINE ||
		    GetVarcharField(fields[DuckBlockTypes::ELEMENT_TYPE_IDX]) != DuckBlockTypes::INLINE_NOTE) {
			continue;
		}
		auto attrs = ExtractAttributes(fields[DuckBlockTypes::ATTRIBUTES_IDX]);
		auto it = attrs.find(DuckBlockTypes::ATTR_ID);
		if (it != attrs.end() && !it->second.empty()) {
			ids.insert(it->second);
		}
	}
	return ids;
}

void WebbedDuckBlockFunctions::DuckBlocksToHtmlFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &blocks_vector = args.data[0];
	auto count = args.size();

	for (idx_t i = 0; i < count; i++) {
		auto blocks_value = blocks_vector.GetValue(i);

		if (blocks_value.IsNull()) {
			result.SetValue(i, Value(""));
			continue;
		}

		std::stringstream html;
		auto &blocks_list = ListValue::GetChildren(blocks_value);
		std::set<size_t> consumed_indices; // Track consumed inline children
		vector<OpenContainer> open_containers;
		std::set<std::string> note_ids = InlineNoteIds(blocks_list);
		std::streamoff plain_end = -1; // Output length after the last plain block

		// Use index-based iteration for consuming look-ahead
		for (size_t block_idx = 0; block_idx < blocks_list.size(); block_idx++) {
			// Skip if already consumed as inline child
			if (consumed_indices.count(block_idx)) {
				continue;
			}

			auto &block = blocks_list[block_idx];
			if (block.IsNull()) {
				continue;
			}

			auto &struct_values = StructValue::GetChildren(block);
			// Struct format: kind, element_type, content, level, encoding, attributes, element_order
			// All VARCHAR fields may be NULL (e.g. parent elements with inline children have NULL content)
			std::string kind = GetVarcharField(struct_values[DuckBlockTypes::KIND_IDX]);
			std::string element_type = GetVarcharField(struct_values[DuckBlockTypes::ELEMENT_TYPE_IDX]);
			std::string content = GetVarcharField(struct_values[DuckBlockTypes::CONTENT_IDX]);
			Value level_val = struct_values[DuckBlockTypes::LEVEL_IDX];
			std::string encoding = GetVarcharField(struct_values[DuckBlockTypes::ENCODING_IDX]);
			Value attrs_val = struct_values[DuckBlockTypes::ATTRIBUTES_IDX];

			// Extract attributes from MAP using helper
			std::map<std::string, std::string> attrs = ExtractAttributes(attrs_val);

			// Close every container whose scope this block has left.
			int32_t cur_level = EffectiveLevel(level_val);
			while (!open_containers.empty() && open_containers.back().level >= cur_level) {
				html << open_containers.back().close_tag;
				open_containers.pop_back();
			}

			// Check if this is an inline element
			if (kind == DuckBlockTypes::KIND_INLINE) {
				// Render standalone inline element
				html << RenderInlineElementToHtml(element_type, content, attrs);
				continue;
			}

			// Allowlist, not a blocklist: only 'block', 'inline', or an empty/NULL
			// kind render as body content (an existing robustness test pins NULL
			// kind as a block). Anything else -- e.g. kind='value' -- is document
			// metadata, not body prose. Its children follow at level+1 carrying
			// ordinary kinds (an 'inlines' value's children are kind='inline', a
			// 'blocks' value's children are kind='block'), so skipping the marker
			// alone is not enough: skip its entire level scope -- the marker plus
			// every following block whose level is strictly greater than the
			// marker's, stopping at the first block back at or above the marker's
			// own level.
			//
			// A non-body marker never OPENS a container: this skip is reached
			// only for kind != 'block', and the block branches below -- the only
			// place anything is pushed onto open_containers -- are never reached
			// for it. But it DOES participate in CLOSING one: the close loop
			// above runs for every block regardless of kind, using cur_level
			// computed from THIS marker's own level, before this check is ever
			// reached. So a marker whose level places it as a sibling of an open
			// container closes that container, same as an ordinary block would --
			// see the two discriminating tests below.
			if (!kind.empty() && kind != DuckBlockTypes::KIND_BLOCK) {
				SkipLevelScope(blocks_list, block_idx, cur_level, consumed_indices);
				continue;
			}

			// A footnote body that an inline note in this document references is already printed inside that note
			// (#272, ruled on duckdb_panduck#85). Skip the div and its level scope. Citation bodies, unreferenced
			// footnote bodies and an empty id stay visible.
			if (element_type == DuckBlockTypes::TYPE_DIV && attrs.count(DuckBlockTypes::ATTR_SOURCE_TYPE) &&
			    attrs[DuckBlockTypes::ATTR_SOURCE_TYPE] == SOURCE_TYPE_FOOTNOTE &&
			    attrs.count(DuckBlockTypes::ATTR_ID) && note_ids.count(attrs[DuckBlockTypes::ATTR_ID])) {
				SkipLevelScope(blocks_list, block_idx, cur_level, consumed_indices);
				continue;
			}

			// Generate HTML based on block element type
			if (element_type == DuckBlockTypes::TYPE_HEADING) {
				// Read heading level from attributes; non-numeric values fall back to the default
				int lvl = 1;
				if (attrs.count(DuckBlockTypes::ATTR_HEADING_LEVEL)) {
					int32_t parsed_lvl;
					if (TryCast::Operation(string_t(attrs[DuckBlockTypes::ATTR_HEADING_LEVEL]), parsed_lvl, false)) {
						lvl = parsed_lvl;
					}
				}
				if (lvl < 1)
					lvl = 1;
				if (lvl > 6)
					lvl = 6;
				html << "<h" << lvl << PassthroughAttrs(attrs) << ">";

				// Render block's own content if present. With inline children beside it, a
				// heading's content is the DERIVED flattened title and the children are
				// authoritative (duck_blocks spec): writing both printed the title twice.
				if (!content.empty() && !HasInlineChildren(blocks_list, block_idx, cur_level)) {
					if (encoding == DuckBlockTypes::ENCODING_HTML) {
						html << content;
					} else {
						html << XMLUtils::HTMLEscape(content);
					}
				}

				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);

				html << "</h" << lvl << ">";
			} else if (element_type == DuckBlockTypes::TYPE_PARAGRAPH) {
				html << "<p" << PassthroughAttrs(attrs) << ">";

				// Render block's own content if present
				if (!content.empty()) {
					if (encoding == DuckBlockTypes::ENCODING_HTML) {
						html << content;
					} else {
						html << XMLUtils::HTMLEscape(content);
					}
				}

				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);

				html << "</p>";
			} else if (element_type == DuckBlockTypes::TYPE_CODE) {
				std::string lang_class = "";
				if (attrs.count("language")) {
					lang_class = "language-" + attrs["language"];
				}
				if (cur_level < MAX_DUCK_BLOCK_CONTAINER_LEVEL) {
					html << "<pre" << PassthroughAttrs(attrs) << "><code"
					     << (lang_class.empty() ? "" : " class=\"" + XMLUtils::HTMLEscape(lang_class) + "\"") << ">"
					     << XMLUtils::HTMLEscape(content) << "</code></pre>";
				} else {
					// A <code> here would nest past the parser's depth limit. The <pre> carries the language instead.
					std::string pre_class = lang_class;
					if (attrs.count("class") && !attrs["class"].empty()) {
						pre_class += (pre_class.empty() ? "" : " ") + attrs["class"];
					}
					html << "<pre" << PassthroughAttrs(attrs, {"class"})
					     << (pre_class.empty() ? "" : " class=\"" + XMLUtils::HTMLEscape(pre_class) + "\"") << ">"
					     << XMLUtils::HTMLEscape(content) << "</pre>";
				}
			} else if (element_type == DuckBlockTypes::TYPE_BLOCKQUOTE) {
				html << "<blockquote" << PassthroughAttrs(attrs) << ">";
				if (!content.empty()) {
					if (encoding == DuckBlockTypes::ENCODING_HTML) {
						html << content;
					} else {
						html << XMLUtils::HTMLEscape(content);
					}
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</blockquote>", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_LIST) {
				// list_type is canonical (spec 6.x, see the 3.0 -> 4.0 changelog
				// entry in duck_block_vocabulary.hpp); attributes['ordered'] is a
				// legacy alias kept for producers that predate list_type. When both
				// are present and disagree, list_type wins.
				//
				// list_type='definition' -> <dl>, dl-as-definition-list migration.
				// Distinct from the ordered/bullet choice below: a definition list
				// has no ordered variant, so `ordered` and `start` are simply
				// irrelevant to it rather than computed and ignored.
				std::string list_type =
				    attrs.count(DuckBlockTypes::ATTR_LIST_TYPE) ? attrs[DuckBlockTypes::ATTR_LIST_TYPE] : "";
				bool is_definition = list_type == DuckBlockTypes::LIST_TYPE_DEFINITION;
				bool ordered;
				if (is_definition) {
					ordered = false;
				} else if (!list_type.empty()) {
					ordered = list_type == DuckBlockTypes::LIST_TYPE_ORDERED;
				} else {
					ordered = attrs.count("ordered") && attrs["ordered"] == "true";
				}
				std::string tag = is_definition ? "dl" : (ordered ? "ol" : "ul");
				html << "<" << tag << PassthroughAttrs(attrs, {"start"});
				if (ordered && attrs.count("start")) {
					html << " start=\"" << XMLUtils::HTMLEscape(attrs["start"]) << "\"";
				}
				html << ">";
				// The JSON-items shape (a flat array of strings) is a bullet/ordered
				// convenience with no definition-list equivalent -- a definition
				// list's items are always the structural list_item children below,
				// never this shape. Guarded so a definition list's content, if ever
				// non-empty JSON, cannot emit stray <li>s inside a <dl>.
				if (!is_definition && encoding == DuckBlockTypes::ENCODING_JSON && !content.empty()) {
					yyjson_doc *doc = yyjson_read(content.c_str(), content.size(), 0);
					if (doc) {
						yyjson_val *root = yyjson_doc_get_root(doc);
						if (yyjson_is_arr(root)) {
							size_t idx, max;
							yyjson_val *item;
							yyjson_arr_foreach(root, idx, max, item) {
								if (yyjson_is_str(item)) {
									html << "<li>"
									     << XMLUtils::HTMLEscape(
									            std::string(yyjson_get_str(item), yyjson_get_len(item)))
									     << "</li>";
								}
							}
						}
						yyjson_doc_free(doc);
					}
				}
				// A structural list (NULL/empty content) leaves its close tag open:
				// its list_item children are separate, deeper-level entries in the
				// run, rendered by the loop's own list_item branch below, exactly
				// like blockquote/section/div. The JSON-items shape above already
				// wrote its own <li>s inline and has no such children, so deferring
				// the close costs it nothing -- it is simply closed at the next
				// sibling or at the end-of-run drain instead of immediately, with
				// identical output either way.
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</" + tag + ">", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_LIST_ITEM) {
				// A container by the established pattern (blockquote/section/div):
				// open tag, own content if non-empty, ConsumeInlineChildren for any
				// inline run directly beside it, then push the close tag. One
				// branch keyed on whether content is empty -- not two cases keyed on
				// which producer made it: a tight item carries its text directly in
				// content (Pandoc's Plain), a loose item carries NULL content and a
				// `paragraph` block child (Pandoc's Para) that the outer loop renders
				// on its own next iteration, inside this list_item's still-open scope.
				//
				// role='term'/'definition' selects <dt>/<dd> for a definition list;
				// no role (or any other role) stays <li>, today's behaviour. See
				// ListItemTagForRole for why role is validated rather than
				// interpolated.
				std::string item_role = attrs.count(DuckBlockTypes::ATTR_ROLE) ? attrs[DuckBlockTypes::ATTR_ROLE] : "";
				std::string item_tag = ListItemTagForRole(item_role);
				html << "<" << item_tag << PassthroughAttrs(attrs) << ">";
				if (!content.empty()) {
					if (encoding == DuckBlockTypes::ENCODING_HTML) {
						html << content;
					} else {
						html << XMLUtils::HTMLEscape(content);
					}
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</" + item_tag + ">", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_TABLE) {
				// attributes['caption'] (#274) is the <caption> element, not an attribute of <table>.
				std::string caption = attrs.count("caption") ? attrs["caption"] : "";
				if (encoding == DuckBlockTypes::ENCODING_JSON && !content.empty()) {
					// table > tbody > tr > td is three levels below the table. At the depth limit the table drops the
					// optional sections, which a source table without them needs no room for.
					html << TableJsonToHtml(content, PassthroughAttrs(attrs, {"caption"}),
					                        cur_level + 3 <= MAX_DUCK_BLOCK_CONTAINER_LEVEL, caption);
				} else {
					html << "<table" << PassthroughAttrs(attrs, {"caption"}) << ">";
					if (!caption.empty()) {
						html << "<caption>" << XMLUtils::HTMLEscape(caption) << "</caption>";
					}
					html << "</table>";
				}
			} else if (element_type == DuckBlockTypes::TYPE_HR) {
				html << "<hr" << PassthroughAttrs(attrs) << ">";
			} else if (element_type == DuckBlockTypes::TYPE_IMAGE) {
				std::string src = attrs.count("src") ? attrs["src"] : "";
				std::string alt = attrs.count("alt") ? attrs["alt"] : "";
				// The duck_block content rule allows a single text child to be
				// carried in `content` rather than duplicated into an attribute,
				// so a conforming producer may put alt text ONLY in `content`.
				// Fall back to it when attributes['alt'] is absent or empty, but
				// prefer the attribute when both are present -- that is today's
				// behaviour and must not change. webbed's OWN reader happens to
				// write alt into both content and attributes['alt'], which is why
				// a round trip through webbed's reader can never surface this: two
				// copies written by the same party can't disagree with each other.
				// Whether the reader should stop double-writing is a duck_block
				// schema question that belongs to duck_block_utils, not here.
				//
				// NOTE: INLINE_IMAGE's branch in RenderInlineElementToHtml (above,
				// near the top of this file) implements the OPPOSITE precedence --
				// content wins there. That is a known inconsistency between the
				// block and inline paths, not a decision either one made
				// deliberately; both are pinned as-is in
				// test/sql/duck_block_writer_contract.test using distinct
				// content/attribute values (the only way to make the divergence
				// observable at all).
				if (alt.empty() && !content.empty()) {
					alt = content;
				}
				std::string title = attrs.count("title") ? attrs["title"] : "";
				html << "<img" << PassthroughAttrs(attrs, {"src", "alt", "title"}) << " src=\""
				     << XMLUtils::HTMLEscape(src) << "\"";
				if (!alt.empty()) {
					html << " alt=\"" << XMLUtils::HTMLEscape(alt) << "\"";
				}
				if (!title.empty()) {
					html << " title=\"" << XMLUtils::HTMLEscape(title) << "\"";
				}
				html << ">";
			} else if (element_type == DuckBlockTypes::TYPE_RAW) {
				// Pass through raw content
				html << content;
			} else if (element_type == DuckBlockTypes::TYPE_SECTION) {
				std::string role = attrs.count(DuckBlockTypes::ATTR_ROLE) ? attrs[DuckBlockTypes::ATTR_ROLE] : "";
				std::string tag = SectionTagForRole(role);
				html << "<" << tag << PassthroughAttrs(attrs) << ">";
				if (!content.empty()) {
					html << XMLUtils::HTMLEscape(content);
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</" + tag + ">", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_FIGURE) {
				html << "<figure" << PassthroughAttrs(attrs) << ">";
				if (!content.empty()) {
					html << XMLUtils::HTMLEscape(content);
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</figure>", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_CAPTION) {
				std::string caption_role =
				    attrs.count(DuckBlockTypes::ATTR_ROLE) ? attrs[DuckBlockTypes::ATTR_ROLE] : "";
				std::string caption_tag = CaptionTagForRole(caption_role);
				html << "<" << caption_tag << PassthroughAttrs(attrs) << ">";
				if (!content.empty()) {
					html << XMLUtils::HTMLEscape(content);
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</" + caption_tag + ">", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_DEFLIST) {
				html << "<dl" << PassthroughAttrs(attrs) << ">";
				if (encoding == DuckBlockTypes::ENCODING_JSON && !content.empty()) {
					yyjson_doc *doc = yyjson_read(content.c_str(), content.size(), 0);
					if (doc) {
						yyjson_val *root = yyjson_doc_get_root(doc);
						if (yyjson_is_arr(root)) {
							size_t idx, max;
							yyjson_val *entry;
							yyjson_arr_foreach(root, idx, max, entry) {
								if (!yyjson_is_obj(entry)) {
									continue;
								}
								yyjson_val *term = yyjson_obj_get(entry, "term");
								if (term && yyjson_is_str(term)) {
									html << "<dt>" << XMLUtils::HTMLEscape(yyjson_get_str(term)) << "</dt>";
								}
								yyjson_val *defs = yyjson_obj_get(entry, "definitions");
								if (defs && yyjson_is_arr(defs)) {
									size_t d_idx, d_max;
									yyjson_val *d;
									yyjson_arr_foreach(defs, d_idx, d_max, d) {
										if (yyjson_is_str(d)) {
											html << "<dd>" << XMLUtils::HTMLEscape(yyjson_get_str(d)) << "</dd>";
										}
									}
								}
							}
						}
						yyjson_doc_free(doc);
					}
				}
				html << "</dl>";
			} else if (element_type == DuckBlockTypes::TYPE_DIV || element_type == DuckBlockTypes::TYPE_GENERIC) {
				std::string tag = "div";
				if (element_type == DuckBlockTypes::TYPE_GENERIC) {
					std::string st =
					    attrs.count(DuckBlockTypes::ATTR_SOURCE_TYPE) ? attrs[DuckBlockTypes::ATTR_SOURCE_TYPE] : "";
					tag = GenericTagForSourceType(st);
					if (tag.empty()) {
						// Not allowlisted: fall through to the terminal fallback shape --
						// deliberately parallel to it (and to the inline-side fallback in
						// RenderInlineElementToHtml): source_type is carried when present,
						// and any inline children are consumed so they render inside the
						// wrapper instead of spilling out as later siblings. This is a
						// leaf, not a new open container -- no push onto open_containers.
						html << "<div data-duck-block-type=\"" << XMLUtils::HTMLEscape(element_type) << "\"";
						if (attrs.count(DuckBlockTypes::ATTR_SOURCE_TYPE)) {
							html << " data-source-type=\""
							     << XMLUtils::HTMLEscape(attrs[DuckBlockTypes::ATTR_SOURCE_TYPE]) << "\"";
						}
						html << ">" << XMLUtils::HTMLEscape(content);
						ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
						html << "</div>";
						continue;
					}
				}
				html << "<" << tag << PassthroughAttrs(attrs) << ">";
				if (!content.empty()) {
					html << XMLUtils::HTMLEscape(content);
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				CheckContainerLevel(cur_level);
				open_containers.push_back({"</" + tag + ">", cur_level});
			} else if (element_type == DuckBlockTypes::TYPE_METADATA) {
				// Output as script block with frontmatter MIME type for round-trip preservation
				html << "<script type=\"" << DuckBlockTypes::FRONTMATTER_MIME_TYPE << "\">\n";
				html << EscapeScriptData(content);
				html << "\n</script>";
			} else if (element_type == DuckBlockTypes::TYPE_PLAIN) {
				// plain is bare escaped text with NO wrapper element -- that is what
				// lets a lone text run that has nowhere else to live (beside a block
				// sibling, or under a transparent wrapper) round-trip byte-exact back
				// to the source text instead of gaining structure the source never
				// had. Deliberately NOT <p>: a paragraph wrapper would assert
				// paragraph semantics plain exists specifically to deny, and would
				// break the round trip (see duck_block_html_structure.test).
				//
				// With no tag between two sibling plain runs their words would join, so a newline goes between them.
				// HTML shows it as one space and it adds no element. A run that already ends in whitespace needs none.
				if (plain_end > 0 && plain_end == static_cast<std::streamoff>(html.tellp())) {
					html.seekg(plain_end - 1);
					if (!StringUtil::CharacterIsSpace(static_cast<char>(html.peek()))) {
						html << '\n';
					}
				}
				if (!content.empty()) {
					if (encoding == DuckBlockTypes::ENCODING_HTML) {
						html << content;
					} else {
						html << XMLUtils::HTMLEscape(content);
					}
				}
				ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
				plain_end = static_cast<std::streamoff>(html.tellp());
			} else {
				// Terminal fallback. Deliberately ugly: a fallback that renders
				// cleanly is a fallback nobody fixes. Text is preserved and the
				// unmapped type is named and greppable -- the opposite of the
				// silent drop this replaces.
				//
				// Guarded on a NON-EMPTY element_type: the fallback exists to make
				// an unmapped but *named* type visible (e.g. version skew between
				// a producer and this renderer -- 'no_such_type' is real,
				// recoverable information). An absent element_type carries no
				// identity to make visible; emitting data-duck-block-type="" would
				// be noise, not recovery. duck_block_robustness.test pins malformed
				// blocks (NULL/empty element_type) as rendering nothing -- do not
				// "fix" this guard back to unconditional.
				//
				// Parallel to the not-allowlisted-generic fallback above and to the
				// inline-side fallback in RenderInlineElementToHtml: source_type is
				// carried when present, and inline children are consumed so they
				// render inside the wrapper rather than spilling out as later
				// siblings. Still a leaf -- no push onto open_containers.
				if (!element_type.empty()) {
					html << "<div data-duck-block-type=\"" << XMLUtils::HTMLEscape(element_type) << "\"";
					if (attrs.count(DuckBlockTypes::ATTR_SOURCE_TYPE)) {
						html << " data-source-type=\"" << XMLUtils::HTMLEscape(attrs[DuckBlockTypes::ATTR_SOURCE_TYPE])
						     << "\"";
					}
					html << ">" << XMLUtils::HTMLEscape(content);
					ConsumeInlineChildren(blocks_list, block_idx, consumed_indices, html, cur_level);
					html << "</div>";
				}
			}
		}

		// Close anything still open at end of list, so output is always balanced.
		while (!open_containers.empty()) {
			html << open_containers.back().close_tag;
			open_containers.pop_back();
		}

		result.SetValue(i, Value(html.str()));
	}
}

// ============================================================================
// read_html_blocks & parse_html_blocks Table Functions
// ============================================================================

// ignore_errors skips a document error, such as a libxml2 parser limit. Out of memory, IO errors, interrupts and other
// failures still raise.
static bool IsDocumentError(const std::exception &e) {
	return ErrorData(e).Type() == ExceptionType::INVALID_INPUT;
}

struct HTMLBlocksReadFunctionData : public TableFunctionData {
	vector<string> files;
	// The size each file's glob reported, when the filesystem reports one.
	vector<optional_idx> file_sizes;
	bool include_filename = false;
	// filename := 'src_path' names the column, as read_csv/read_json/read_parquet do.
	std::string filename_column = "filename";
	CaptureSpec capture = CaptureSpec::Default();
	bool ignore_errors = false;
	idx_t max_file_size = 2147483648ULL; // 2GB default
};

// Holds one document's blocks and emits them a chunk at a time. The first chunk's worth stays in a staging chunk. Past
// that, rows go to a ColumnDataCollection, which the buffer manager tracks and can spill. Each row has the seven
// canonical fields. The reader fills any filename column itself.
class DuckBlockRowBuffer : public DuckBlockSink {
public:
	explicit DuckBlockRowBuffer(ClientContext &context) : context(context) {
		auto block_type = DuckBlockTypes::DuckBlockType();
		for (auto &child : StructType::GetChildTypes(block_type)) {
			types.push_back(child.second);
		}
	}

	void Append(Value block) override {
		if (!stage) {
			stage = make_uniq<DataChunk>();
			stage->Initialize(Allocator::Get(context), types);
		} else if (stage->size() == STANDARD_VECTOR_SIZE) {
			FlushStage();
		}
		auto &fields = StructValue::GetChildren(block);
		auto row = stage->size();
		for (idx_t col = 0; col < types.size(); col++) {
			stage->data[col].SetValue(row, fields[col]);
		}
		CompatSetOutputCardinality(*stage, row + 1);
	}

	// Copies rows into the first columns of `output` from output_idx until it is full. Returns false once every row
	// has been emitted, leaving the buffer empty. A document that fits one chunk is emitted from the stage, and only
	// a larger one goes through the collection.
	bool Emit(DataChunk &output, idx_t &output_idx) {
		if (!rows) {
			if (stage && stage_pos < stage->size()) {
				auto count = MinValue<idx_t>(stage->size() - stage_pos, STANDARD_VECTOR_SIZE - output_idx);
				CopyRows(*stage, stage_pos, count, output, output_idx);
				stage_pos += count;
				if (stage_pos < stage->size()) {
					return true;
				}
			}
			Clear();
			return false;
		}
		FlushStage();
		if (!scan_chunk) {
			// Copy strings out of the collection's blocks, so emitted rows don't pin them
			rows->InitializeScan(scan, ColumnDataScanProperties::DISALLOW_ZERO_COPY);
			scan_chunk = make_uniq<DataChunk>();
			rows->InitializeScanChunk(*scan_chunk);
			scan_pos = 0;
		}
		while (output_idx < STANDARD_VECTOR_SIZE) {
			if (scan_pos == scan_chunk->size()) {
				if (!rows->Scan(scan, *scan_chunk)) {
					Clear();
					return false;
				}
				scan_pos = 0;
			}
			auto count = MinValue<idx_t>(scan_chunk->size() - scan_pos, STANDARD_VECTOR_SIZE - output_idx);
			CopyRows(*scan_chunk, scan_pos, count, output, output_idx);
			scan_pos += count;
		}
		return true;
	}

	// Empties the buffer and keeps the stage's allocation for the next document.
	void Clear() {
		rows.reset();
		if (stage) {
			stage->Reset();
		}
		stage_pos = 0;
		scan_chunk.reset();
		scan_pos = 0;
	}

private:
	// Copies strings into output's own heap, so the rows outlive `source`.
	void CopyRows(DataChunk &source, idx_t offset, idx_t count, DataChunk &output, idx_t &output_idx) {
		for (idx_t col = 0; col < types.size(); col++) {
			VectorOperations::Copy(source.data[col], output.data[col], offset + count, offset, output_idx);
		}
		output_idx += count;
	}

	void FlushStage() {
		if (!stage || stage->size() == 0) {
			return;
		}
		if (!rows) {
			rows = make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(context), types);
		}
		rows->Append(*stage);
		stage->Reset();
	}

	ClientContext &context;
	vector<LogicalType> types;
	unique_ptr<DataChunk> stage;
	// The next stage row to emit, while every row is still in the stage.
	idx_t stage_pos = 0;
	unique_ptr<ColumnDataCollection> rows;
	ColumnDataScanState scan;
	unique_ptr<DataChunk> scan_chunk;
	idx_t scan_pos = 0;
};

// Thrown from a parse's read when its DOM's estimate doesn't fit what the other parses left of memory_limit.
struct HTMLBudgetExceeded : public std::exception {
	HTMLBudgetExceeded(idx_t estimate, bool others_held) : estimate(estimate), others_held(others_held) {
	}
	const char *what() const noexcept override {
		return "HTML DOM memory budget exceeded";
	}
	// The DOM's estimate with the growth that didn't fit.
	idx_t estimate;
	// Whether other parses held part of the budget, so the file may fit alone.
	bool others_held;
};

// memory_limit shared by the DOMs read_html_blocks parses at once, which libxml2 allocates outside the buffer manager.
// Each parse reserves its DOMCostCounter estimate as it reads and fails rather than waiting. A file that failed while
// other parses held memory is reparsed alone: it asks for an exclusive turn, new files aren't claimed until it ends,
// and it starts once the parses in flight have released theirs. A thread waits only while it holds no reservation.
struct HTMLDOMBudget {
	std::mutex lock;
	std::condition_variable changed;
	idx_t limit = 0;
	idx_t reserved = 0;
	bool exclusive = false;

	// A parse that holds nothing waits out another's exclusive turn, which began once the bytes reserved reached 0.
	bool TryReserve(idx_t bytes, idx_t held, bool owns_exclusive, bool &others_held) {
		std::unique_lock<std::mutex> guard(lock);
		if (held == 0 && !owns_exclusive) {
			changed.wait(guard, [&] { return !exclusive; });
		}
		if (reserved + bytes > limit) {
			others_held = reserved > held;
			return false;
		}
		reserved += bytes;
		return true;
	}
	void Release(idx_t bytes) {
		std::lock_guard<std::mutex> guard(lock);
		reserved -= bytes;
		changed.notify_all();
	}
	// Returns once the caller may parse alone, or false after another thread's exclusive turn, which it waits out.
	bool BeginExclusive() {
		std::unique_lock<std::mutex> guard(lock);
		if (exclusive) {
			changed.wait(guard, [&] { return !exclusive; });
			return false;
		}
		exclusive = true;
		changed.wait(guard, [&] { return reserved == 0; });
		return true;
	}
	void EndExclusive() {
		std::lock_guard<std::mutex> guard(lock);
		exclusive = false;
		changed.notify_all();
	}
};

// One parse's share of an HTMLDOMBudget, released when the DOM is freed.
class HTMLDOMReservation {
public:
	explicit HTMLDOMReservation(HTMLDOMBudget &budget) : budget(budget) {
	}
	~HTMLDOMReservation() {
		Release();
	}
	void Reserve(idx_t bytes) {
		bool others_held = false;
		if (!budget.TryReserve(bytes, held, exclusive, others_held)) {
			throw HTMLBudgetExceeded(held + bytes, others_held);
		}
		held += bytes;
	}
	void ReleaseBytes() {
		if (held > 0) {
			budget.Release(held);
			held = 0;
		}
	}
	void Release() {
		ReleaseBytes();
		if (exclusive) {
			budget.EndExclusive();
			exclusive = false;
		}
	}

	HTMLDOMBudget &budget;
	idx_t held = 0;
	bool exclusive = false;
};

struct HTMLBlocksReadGlobalState : public GlobalTableFunctionState {
	vector<string> files;
	idx_t next_file_index = 0;
	idx_t max_threads = 1;
	HTMLDOMBudget budget;

	idx_t MaxThreads() const override {
		return max_threads;
	}

	// Waits out an exclusive parse, so its file starts once the parses in flight end.
	idx_t ClaimNextFile() {
		std::unique_lock<std::mutex> guard(budget.lock);
		budget.changed.wait(guard, [&] { return !budget.exclusive; });
		if (next_file_index >= files.size()) {
			return DConstants::INVALID_INDEX;
		}
		return next_file_index++;
	}
};

// Parses a file within the shared budget, reparsing it alone when other parses held the memory it needed. The
// reservation holds the DOM's estimate until the caller frees the DOM. A file that doesn't fit alone raises, or
// returns no document when skip_oversize is set.
static XMLDocPtr ParseHTMLFileInBudget(FileSystem &fs, const string &path, unique_ptr<FileHandle> handle,
                                       HTMLDOMReservation &reservation, bool skip_oversize) {
	auto reserve = [&](idx_t bytes) {
		reservation.Reserve(bytes);
	};
	// A pipe can't be read twice, so it parses alone from the start.
	while (!handle->CanSeek() && !reservation.exclusive) {
		reservation.exclusive = reservation.budget.BeginExclusive();
	}
	while (true) {
		try {
			return ParseHTMLFile(*handle, reserve);
		} catch (HTMLBudgetExceeded &e) {
			reservation.ReleaseBytes();
			if (reservation.exclusive || !e.others_held) {
				if (skip_oversize) {
					return XMLDocPtr();
				}
				throw OutOfMemoryException(
				    "Reading '%s' needs more than memory_limit (%s) for its parsed document, by an estimate of at "
				    "least %s. Raise memory_limit to read it.",
				    path, StringUtil::BytesToHumanReadableString(reservation.budget.limit),
				    StringUtil::BytesToHumanReadableString(e.estimate));
			}
			handle.reset();
			reservation.exclusive = reservation.budget.BeginExclusive();
			handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		}
	}
}

struct HTMLBlocksReadLocalState : public LocalTableFunctionState {
	static constexpr idx_t FILE_SHIFT = FileBatchIndex::CHUNK_BITS;

	explicit HTMLBlocksReadLocalState(ClientContext &context) : blocks(context) {
	}

	idx_t file_index = DConstants::INVALID_INDEX;
	string current_filename;
	idx_t chunk_counter = 0;
	idx_t last_batch_index = 0;
	bool have_file = false;

	DuckBlockRowBuffer blocks;
};

unique_ptr<FunctionData> WebbedDuckBlockFunctions::ReadHTMLBlocksBind(ClientContext &context,
                                                                      TableFunctionBindInput &input,
                                                                      vector<LogicalType> &return_types,
                                                                      vector<CompatName> &names) {
	auto result = make_uniq<HTMLBlocksReadFunctionData>();
	RejectNullBooleanParameters(input.named_parameters);

	if (input.inputs.empty()) {
		throw InvalidInputException(
		    "read_html_blocks requires at least one argument (file pattern or array of file patterns)");
	}

	vector<string> file_patterns;
	const auto &first_input = input.inputs[0];
	if (first_input.type().id() == LogicalTypeId::VARCHAR) {
		file_patterns.push_back(first_input.ToString());
	} else if (first_input.type().id() == LogicalTypeId::LIST) {
		auto &list_children = ListValue::GetChildren(first_input);
		for (const auto &child : list_children) {
			if (child.IsNull()) {
				throw InvalidInputException("read_html_blocks cannot process NULL file patterns");
			}
			if (child.type().id() != LogicalTypeId::VARCHAR) {
				throw InvalidInputException("read_html_blocks array parameter must contain only strings");
			}
			file_patterns.push_back(child.ToString());
		}
	} else {
		throw InvalidInputException("read_html_blocks first argument must be a string or array of strings");
	}

	auto &fs = FileSystem::GetFileSystem(context);
	auto allow_empty_param = input.named_parameters.find("allow_empty");
	bool allow_empty = allow_empty_param != input.named_parameters.end() && allow_empty_param->second.GetValue<bool>();
	// A pattern that matches nothing raises, ignore_errors or not: the rule of read_xml and read_json (#335).
	// allow_empty skips it, and no file at all reads as no rows, as in read_xml.
	for (auto &file : GlobFilePatterns(fs, file_patterns, allow_empty)) {
		result->file_sizes.push_back(GlobbedFileSize(file));
		result->files.push_back(std::move(file.path));
	}

	if (result->files.empty() && !allow_empty) {
		string pattern_str = file_patterns.size() == 1 ? file_patterns[0] : "provided patterns";
		throw InvalidInputException("No files found matching pattern: %s", pattern_str);
	}

	for (auto &kv : input.named_parameters) {
		if (kv.first == "filename") {
			// Same contract as DuckDB core's readers: a boolean adds a column named
			// `filename`; a string adds it under that name.
			if (kv.second.type().id() == LogicalTypeId::VARCHAR) {
				result->include_filename = true;
				result->filename_column = StringValue::Get(kv.second);
			} else {
				result->include_filename = kv.second.DefaultCastAs(LogicalType::BOOLEAN).GetValue<bool>();
			}
		} else if (kv.first == "file_path" || kv.first == "include_filepath") {
			// Deprecated spellings, kept for one release; `filename` is the name
			// shared with core and with every sibling duck_block extension.
			result->include_filename = kv.second.GetValue<bool>();
		} else if (kv.first == "capture_attributes") {
			result->capture = ParseCaptureSpec(kv.second);
		} else if (kv.first == "ignore_errors") {
			result->ignore_errors = kv.second.GetValue<bool>();
		} else if (kv.first == "maximum_file_size") {
			result->max_file_size = MaximumFileSizeParameter(kv.second);
		}
	}

	names.push_back("kind");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("element_type");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("content");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("level");
	return_types.push_back(LogicalType::INTEGER);

	names.push_back("encoding");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("attributes");
	return_types.push_back(LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));

	names.push_back("element_order");
	return_types.push_back(LogicalType::INTEGER);

	// TRAILING, after the seven canonical fields -- not first, where it sat
	// before. duck_block spec 6.4 keys 8-field acceptance on the exact type
	// (seven canonical fields, then filename VARCHAR), and every consumer reads
	// the struct by index, so a leading column would put the file path where
	// each of them expects `kind`. Leading refused to bind at all -- a loud
	// error -- which is the only reason it never became silent misreads.
	if (result->include_filename) {
		names.push_back(CompatMakeName(result->filename_column)); // runtime string -> Identifier on v2.0
		return_types.push_back(LogicalType::VARCHAR);
	}

	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> WebbedDuckBlockFunctions::ReadHTMLBlocksInit(ClientContext &context,
                                                                                  TableFunctionInitInput &input) {
	auto result = make_uniq<HTMLBlocksReadGlobalState>();
	auto &bind_data = input.bind_data->Cast<HTMLBlocksReadFunctionData>();
	result->files = bind_data.files;
	// Each thread parses one file at a time into a DOM outside the buffer manager. Threads are capped at the number
	// of DOMs of the largest parsed file that fit in memory_limit. A file past maximum_file_size is never parsed. A
	// size the glob didn't report is read here, and a file that can't be opened raises its error in the scan.
	auto &fs = FileSystem::GetFileSystem(context);
	idx_t largest = 0;
	for (idx_t i = 0; i < result->files.size(); i++) {
		auto size = bind_data.file_sizes[i];
		if (!size.IsValid()) {
			try {
				auto handle = fs.OpenFile(result->files[i], FileFlags::FILE_FLAGS_READ);
				size = optional_idx(fs.GetFileSize(*handle));
			} catch (std::exception &) {
				continue;
			}
		}
		if (size.GetIndex() <= bind_data.max_file_size) {
			largest = MaxValue<idx_t>(largest, size.GetIndex());
		}
	}
	result->max_threads = MaxValue<idx_t>(
	    MinValue<idx_t>(DOMsThatFit(context, largest, DOM_MIN_BYTES_PER_FILE_BYTE), result->files.size()), 1);
	result->budget.limit = BufferManager::GetBufferManager(context).GetMaxMemory();
	return std::move(result);
}

unique_ptr<LocalTableFunctionState>
WebbedDuckBlockFunctions::ReadHTMLBlocksInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                  GlobalTableFunctionState *global_state) {
	return make_uniq<HTMLBlocksReadLocalState>(context.client);
}

OperatorPartitionData WebbedDuckBlockFunctions::ReadHTMLBlocksGetPartitionData(ClientContext &context,
                                                                               TableFunctionGetPartitionInput &input) {
	auto &lstate = input.local_state->Cast<HTMLBlocksReadLocalState>();
	// Each chunk holds one file, and the next file is claimed only on the next call, so file_index
	// still names the tagged chunk's file. chunk_counter has already advanced past it.
	FileBatchIndex::Validate(lstate.file_index, lstate.chunk_counter - 1, lstate.current_filename);
	return OperatorPartitionData(lstate.last_batch_index);
}

void WebbedDuckBlockFunctions::ReadHTMLBlocksFunction(ClientContext &context, TableFunctionInput &data_p,
                                                      DataChunk &output) {
	auto &bind_data = data_p.bind_data->Cast<HTMLBlocksReadFunctionData>();
	auto &gstate = data_p.global_state->Cast<HTMLBlocksReadGlobalState>();
	auto &lstate = data_p.local_state->Cast<HTMLBlocksReadLocalState>();

	auto &fs = FileSystem::GetFileSystem(context);
	idx_t output_idx = 0;

	// No row-count bound here: the loop ends because every `continue` below consumes one claimed
	// file. A new `continue` must do the same, or this worker never returns.
	while (true) {
		if (!lstate.have_file) {
			idx_t claimed = gstate.ClaimNextFile();
			if (claimed == DConstants::INVALID_INDEX) {
				break;
			}
			lstate.file_index = claimed;
			lstate.current_filename = gstate.files[claimed];
			lstate.chunk_counter = 0;
			lstate.have_file = true;
			lstate.blocks.Clear();

			try {
				auto file_handle = fs.OpenFile(lstate.current_filename, FileFlags::FILE_FLAGS_READ);
				auto file_size = fs.GetFileSize(*file_handle);
				if (file_size > bind_data.max_file_size) {
					if (!bind_data.ignore_errors) {
						throw InvalidInputException("File %s exceeds maximum size limit (%llu bytes); "
						                            "raise it with the maximum_file_size parameter",
						                            lstate.current_filename, bind_data.max_file_size);
					}
					lstate.have_file = false;
					continue;
				}
				if (DOMsThatFit(context, file_size, DOM_MIN_BYTES_PER_FILE_BYTE) == 0) {
					// The file can't fit memory_limit even alone, so ignore_errors skips it, as it does a file over
					// maximum_file_size.
					if (bind_data.ignore_errors) {
						lstate.have_file = false;
						continue;
					}
					auto memory = BufferManager::GetBufferManager(context).GetMaxMemory();
					throw OutOfMemoryException(
					    "Reading '%s' (%s) needs at least %llu times its size for the parsed document, more than "
					    "memory_limit (%s). Raise memory_limit to read it.",
					    lstate.current_filename, StringUtil::BytesToHumanReadableString(file_size),
					    DOM_MIN_BYTES_PER_FILE_BYTE, StringUtil::BytesToHumanReadableString(memory));
				}
				// The parse streams the file, so its bytes are never held whole. The DOM is freed once its
				// blocks are in the row buffer, and then its reservation.
				HTMLDOMReservation reservation(gstate.budget);
				auto doc = ParseHTMLFileInBudget(fs, lstate.current_filename, std::move(file_handle), reservation,
				                                 bind_data.ignore_errors);
				if (doc) {
					WalkHTMLDocument(doc.get(), bind_data.capture, lstate.blocks);
				}
			} catch (const std::exception &e) {
				if (!bind_data.ignore_errors || !IsDocumentError(e)) {
					throw;
				}
				lstate.blocks.Clear();
				lstate.have_file = false;
				continue;
			}
		}

		// Emit blocks from the current file
		auto first_row = output_idx;
		bool more = lstate.blocks.Emit(output, output_idx);
		if (bind_data.include_filename) {
			// Trailing column (spec 6.4)
			Value filename(lstate.current_filename);
			for (idx_t row = first_row; row < output_idx; row++) {
				output.data[DuckBlockTypes::FILENAME_IDX].SetValue(row, filename);
			}
		}

		if (!more) {
			lstate.have_file = false;
			// An empty file yields no rows, so keep claiming rather than returning a 0-row chunk
			// (which DuckDB reads as end-of-data for this worker).
			if (output_idx == 0) {
				continue;
			}
		}

		// The chunk is full or its file is done. One file per output chunk keeps batch indices
		// ordered, so tag and return it; an unfinished file resumes on the next call.
		lstate.last_batch_index = (lstate.file_index << HTMLBlocksReadLocalState::FILE_SHIFT) | lstate.chunk_counter;
		lstate.chunk_counter++;
		break;
	}

	CompatSetOutputCardinality(output, output_idx);
}

struct HTMLBlocksParseFunctionData : public TableFunctionData {
	vector<string> html_contents;
	bool ignore_errors = false;
	CaptureSpec capture = CaptureSpec::Default();
};

struct HTMLBlocksParseGlobalState : public GlobalTableFunctionState {
	vector<string> html_contents;
	std::mutex content_lock;
	idx_t next_index = 0;

	idx_t MaxThreads() const override {
		return html_contents.empty() ? 1 : html_contents.size();
	}

	idx_t ClaimNext() {
		std::lock_guard<std::mutex> guard(content_lock);
		if (next_index >= html_contents.size()) {
			return DConstants::INVALID_INDEX;
		}
		return next_index++;
	}
};

struct HTMLBlocksParseLocalState : public LocalTableFunctionState {
	explicit HTMLBlocksParseLocalState(ClientContext &context) : blocks(context) {
	}

	bool have_item = false;
	DuckBlockRowBuffer blocks;
};

unique_ptr<FunctionData> WebbedDuckBlockFunctions::ParseHTMLBlocksBind(ClientContext &context,
                                                                       TableFunctionBindInput &input,
                                                                       vector<LogicalType> &return_types,
                                                                       vector<CompatName> &names) {
	auto result = make_uniq<HTMLBlocksParseFunctionData>();
	RejectNullBooleanParameters(input.named_parameters);

	if (input.inputs.empty()) {
		throw InvalidInputException("parse_html_blocks requires HTML content as first argument");
	}

	const auto &first_input = input.inputs[0];
	if (first_input.type().id() == LogicalTypeId::VARCHAR || first_input.type() == XMLTypes::HTMLType()) {
		result->html_contents.push_back(first_input.ToString());
	} else if (first_input.type().id() == LogicalTypeId::LIST) {
		auto &list_children = ListValue::GetChildren(first_input);
		for (const auto &child : list_children) {
			if (!child.IsNull()) {
				result->html_contents.push_back(child.ToString());
			}
		}
	} else {
		throw InvalidInputException("parse_html_blocks first argument must be a string or array of strings");
	}

	for (auto &kv : input.named_parameters) {
		if (kv.first == "capture_attributes") {
			result->capture = ParseCaptureSpec(kv.second);
		} else if (kv.first == "ignore_errors") {
			result->ignore_errors = kv.second.GetValue<bool>();
		}
	}

	names.push_back("kind");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("element_type");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("content");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("level");
	return_types.push_back(LogicalType::INTEGER);

	names.push_back("encoding");
	return_types.push_back(LogicalType::VARCHAR);

	names.push_back("attributes");
	return_types.push_back(LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));

	names.push_back("element_order");
	return_types.push_back(LogicalType::INTEGER);

	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> WebbedDuckBlockFunctions::ParseHTMLBlocksInit(ClientContext &context,
                                                                                   TableFunctionInitInput &input) {
	auto result = make_uniq<HTMLBlocksParseGlobalState>();
	auto &bind_data = input.bind_data->Cast<HTMLBlocksParseFunctionData>();
	result->html_contents = bind_data.html_contents;
	return std::move(result);
}

unique_ptr<LocalTableFunctionState>
WebbedDuckBlockFunctions::ParseHTMLBlocksInitLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                   GlobalTableFunctionState *global_state) {
	return make_uniq<HTMLBlocksParseLocalState>(context.client);
}

void WebbedDuckBlockFunctions::ParseHTMLBlocksFunction(ClientContext &context, TableFunctionInput &data_p,
                                                       DataChunk &output) {
	auto &bind_data = data_p.bind_data->Cast<HTMLBlocksParseFunctionData>();
	auto &gstate = data_p.global_state->Cast<HTMLBlocksParseGlobalState>();
	auto &lstate = data_p.local_state->Cast<HTMLBlocksParseLocalState>();

	idx_t output_idx = 0;

	while (output_idx < STANDARD_VECTOR_SIZE) {
		if (!lstate.have_item) {
			idx_t claimed = gstate.ClaimNext();
			if (claimed == DConstants::INVALID_INDEX) {
				break;
			}
			lstate.have_item = true;
			lstate.blocks.Clear();
			try {
				HtmlToDuckBlocks(gstate.html_contents[claimed], bind_data.capture, lstate.blocks);
			} catch (const std::exception &e) {
				if (!bind_data.ignore_errors || !IsDocumentError(e)) {
					throw;
				}
				lstate.blocks.Clear();
				lstate.have_item = false;
				continue;
			}
		}

		if (!lstate.blocks.Emit(output, output_idx)) {
			lstate.have_item = false;
		}
	}

	CompatSetOutputCardinality(output, output_idx);
}

// duck_block spec 6.4 acceptance. DuckDB's own STRUCT-to-STRUCT cast already
// matches children BY NAME and drops the extra one, so an explicit
// `::duck_block[]` of an 8-field list has always worked. What refused the
// IMPLICIT cast was a single rule in the binder: a child-count mismatch costs
// -1. The binder consults REGISTERED casts before that rule, so registering the
// pair with a cost is the whole mechanism -- the bound cast is DuckDB's default,
// unchanged. Same approach as duck_block_utils, so the two agree by construction.
//
// The source type is EXACT. Every consumer reads the struct by index; had this
// been widened by arity, a leading `filename` would have been read as `kind`
// by all of them, silently. Exactness is what makes that a binder error.
static BoundCastInfo BindDefaultCast(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	return DefaultCasts::GetDefaultCastFunction(input, source, target);
}

void WebbedDuckBlockFunctions::Register(ExtensionLoader &loader) {
	{
		auto with_filename = DuckBlockTypes::DuckBlockWithFilenameType();
		loader.RegisterCastFunction(with_filename, DuckBlockTypes::DuckBlockType(), BindDefaultCast, 10);
		loader.RegisterCastFunction(LogicalType::LIST(with_filename), DuckBlockTypes::DuckBlockListType(),
		                            BindDefaultCast, 10);
	}
	// html_to_duck_blocks(html HTML) -> LIST(duck_block)
	ScalarFunctionSet html_to_duck_blocks_set("html_to_duck_blocks");
	// Configure each function fully (bind for capture_attributes, varargs for the
	// named parameter) BEFORE adding it: on DuckDB v2.0 a set member is
	// shared_ptr<const T> and cannot be changed once added, which is why the
	// per-function PreventStructConstantFoldingAndAdd replaced the set-level call.
	ScalarFunction html_to_duck_blocks_html({XMLTypes::HTMLType()}, DuckBlockTypes::DuckBlockListType(),
	                                        HtmlToDuckBlocksFunction, HtmlToDuckBlocksBind);
	html_to_duck_blocks_html.SetFallible();                               // v2.0: HTML parsing can throw
	SetScalarFunctionVarArgs(html_to_duck_blocks_html, LogicalType::ANY); // capture_attributes := ...
	PreventStructConstantFoldingAndAdd(html_to_duck_blocks_set, html_to_duck_blocks_html);
	ScalarFunction html_to_duck_blocks_varchar({LogicalType::VARCHAR}, DuckBlockTypes::DuckBlockListType(),
	                                           HtmlToDuckBlocksFunction, HtmlToDuckBlocksBind);
	html_to_duck_blocks_varchar.SetFallible(); // v2.0: HTML parsing can throw
	SetScalarFunctionVarArgs(html_to_duck_blocks_varchar, LogicalType::ANY);
	PreventStructConstantFoldingAndAdd(html_to_duck_blocks_set, html_to_duck_blocks_varchar);
	{
		CreateScalarFunctionInfo info(std::move(html_to_duck_blocks_set));
		info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
		FunctionDescription desc;
		desc.parameter_names = {"html", "capture_attributes"};
		desc.description = "Parse an HTML document into a list of duck_block structures.";
		desc.examples = {"html_to_duck_blocks('<h1>Title</h1><p>Text</p>')",
		                 "html_to_duck_blocks('<table>...</table>', capture_attributes := true)"};
		desc.categories = {"webbed"};
		info.descriptions.push_back(desc);
		loader.RegisterFunction(std::move(info));
	}

	// duck_blocks_to_html(blocks LIST(duck_block)) -> HTML
	auto duck_blocks_to_html_func = Fallible(ScalarFunction(
	    "duck_blocks_to_html", {DuckBlockTypes::DuckBlockListType()}, XMLTypes::HTMLType(), DuckBlocksToHtmlFunction));
	{
		CreateScalarFunctionInfo info(std::move(duck_blocks_to_html_func));
		info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
		FunctionDescription desc;
		desc.parameter_names = {"blocks"};
		desc.description = "Convert a list of duck_block structures back into an HTML document string.";
		desc.examples = {"duck_blocks_to_html(html_to_duck_blocks('<h1>Title</h1>'))"};
		desc.categories = {"webbed"};
		info.descriptions.push_back(desc);
		loader.RegisterFunction(std::move(info));
	}

	// read_html_blocks table function
	TableFunctionSet read_html_blocks_set("read_html_blocks");

	TableFunction read_html_blocks_single("read_html_blocks", {LogicalType::VARCHAR}, ReadHTMLBlocksFunction,
	                                      ReadHTMLBlocksBind, ReadHTMLBlocksInit);
	DeclareNamedParameters(read_html_blocks_single,
	                       {
	                           {"ignore_errors", LogicalType::BOOLEAN},
	                           {"maximum_file_size", LogicalType::BIGINT},
	                           {"allow_empty", LogicalType::BOOLEAN},
	                           {"filename", LogicalType::ANY}, // BOOLEAN or VARCHAR (column name)
	                           {"capture_attributes", LogicalType::ANY},
	                           {"file_path", LogicalType::BOOLEAN},
	                           {"include_filepath", LogicalType::BOOLEAN},
	                       });
	read_html_blocks_single.init_local = ReadHTMLBlocksInitLocal;
	read_html_blocks_single.get_partition_data = ReadHTMLBlocksGetPartitionData;
	read_html_blocks_set.AddFunction(read_html_blocks_single);

	TableFunction read_html_blocks_array("read_html_blocks", {LogicalType::LIST(LogicalType::VARCHAR)},
	                                     ReadHTMLBlocksFunction, ReadHTMLBlocksBind, ReadHTMLBlocksInit);
	DeclareNamedParameters(read_html_blocks_array,
	                       {
	                           {"ignore_errors", LogicalType::BOOLEAN},
	                           {"maximum_file_size", LogicalType::BIGINT},
	                           {"allow_empty", LogicalType::BOOLEAN},
	                           {"filename", LogicalType::ANY}, // BOOLEAN or VARCHAR (column name)
	                           {"capture_attributes", LogicalType::ANY},
	                           {"file_path", LogicalType::BOOLEAN},
	                           {"include_filepath", LogicalType::BOOLEAN},
	                       });
	read_html_blocks_array.init_local = ReadHTMLBlocksInitLocal;
	read_html_blocks_array.get_partition_data = ReadHTMLBlocksGetPartitionData;
	read_html_blocks_set.AddFunction(read_html_blocks_array);

	{
		CreateTableFunctionInfo info(std::move(read_html_blocks_set));
		info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
		FunctionDescription desc;
		desc.parameter_names = {"file_path"};
		desc.description = "Read an HTML file and return each element as a duck_block row.";
		desc.examples = {"SELECT * FROM read_html_blocks('page.html')"};
		desc.categories = {"webbed"};
		info.descriptions.push_back(desc);
		loader.RegisterFunction(std::move(info));
	}

	// parse_html_blocks table function
	TableFunctionSet parse_html_blocks_set("parse_html_blocks");

	TableFunction parse_html_blocks_varchar("parse_html_blocks", {LogicalType::VARCHAR}, ParseHTMLBlocksFunction,
	                                        ParseHTMLBlocksBind, ParseHTMLBlocksInit);
	DeclareNamedParameters(parse_html_blocks_varchar, {
	                                                      {"ignore_errors", LogicalType::BOOLEAN},
	                                                      {"capture_attributes", LogicalType::ANY},
	                                                  });
	parse_html_blocks_varchar.init_local = ParseHTMLBlocksInitLocal;
	parse_html_blocks_set.AddFunction(parse_html_blocks_varchar);

	TableFunction parse_html_blocks_html("parse_html_blocks", {XMLTypes::HTMLType()}, ParseHTMLBlocksFunction,
	                                     ParseHTMLBlocksBind, ParseHTMLBlocksInit);
	DeclareNamedParameters(parse_html_blocks_html, {
	                                                   {"ignore_errors", LogicalType::BOOLEAN},
	                                                   {"capture_attributes", LogicalType::ANY},
	                                               });
	parse_html_blocks_html.init_local = ParseHTMLBlocksInitLocal;
	parse_html_blocks_set.AddFunction(parse_html_blocks_html);

	TableFunction parse_html_blocks_varchar_list("parse_html_blocks", {LogicalType::LIST(LogicalType::VARCHAR)},
	                                             ParseHTMLBlocksFunction, ParseHTMLBlocksBind, ParseHTMLBlocksInit);
	DeclareNamedParameters(parse_html_blocks_varchar_list, {
	                                                           {"ignore_errors", LogicalType::BOOLEAN},
	                                                           {"capture_attributes", LogicalType::ANY},
	                                                       });
	parse_html_blocks_varchar_list.init_local = ParseHTMLBlocksInitLocal;
	parse_html_blocks_set.AddFunction(parse_html_blocks_varchar_list);

	TableFunction parse_html_blocks_html_list("parse_html_blocks", {LogicalType::LIST(XMLTypes::HTMLType())},
	                                          ParseHTMLBlocksFunction, ParseHTMLBlocksBind, ParseHTMLBlocksInit);
	DeclareNamedParameters(parse_html_blocks_html_list, {
	                                                        {"ignore_errors", LogicalType::BOOLEAN},
	                                                        {"capture_attributes", LogicalType::ANY},
	                                                    });
	parse_html_blocks_html_list.init_local = ParseHTMLBlocksInitLocal;
	parse_html_blocks_set.AddFunction(parse_html_blocks_html_list);

	{
		CreateTableFunctionInfo info(std::move(parse_html_blocks_set));
		info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
		FunctionDescription desc;
		desc.parameter_names = {"html"};
		desc.description = "Parse an HTML string and return each element as a duck_block row.";
		desc.examples = {"SELECT * FROM parse_html_blocks('<h1>Hello</h1><p>World</p>')"};
		desc.categories = {"webbed"};
		info.descriptions.push_back(desc);
		loader.RegisterFunction(std::move(info));
	}
}

// ============================================================================
// Helper functions
// ============================================================================

static void AccumulateTextContent(xmlNodePtr node, std::string &result) {
	if (!node) {
		return;
	}
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			if (child->content) {
				result += reinterpret_cast<const char *>(child->content);
			}
		} else if (child->type == XML_ELEMENT_NODE) {
			std::string tag = reinterpret_cast<const char *>(child->name);
			if (tag == "script" || tag == "style" || tag == "noscript" || tag == "template" || tag == "svg") {
				continue;
			}
			AccumulateTextContent(child, result);
		}
	}
}

static std::string GetNodeTextContent(xmlNodePtr node) {
	if (!node) {
		return "";
	}
	if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
		return node->content ? std::string(reinterpret_cast<const char *>(node->content)) : "";
	}
	std::string tag = node->name ? reinterpret_cast<const char *>(node->name) : "";
	if (tag == "script" || tag == "style") {
		xmlChar *content = xmlNodeGetContent(node);
		if (!content) {
			return "";
		}
		std::string result(reinterpret_cast<const char *>(content));
		xmlFree(content);
		return result;
	}
	std::string result;
	AccumulateTextContent(node, result);
	return result;
}

static std::string GetNodeInnerHTML(xmlNodePtr node, xmlDocPtr doc) {
	if (!node) {
		return "";
	}
	std::string result;
	xmlNodePtr child = node->children;
	while (child) {
		xmlBufferPtr buffer = xmlBufferCreate();
		if (buffer) {
			xmlNodeDump(buffer, doc, child, 0, 0);
			result += std::string(reinterpret_cast<const char *>(xmlBufferContent(buffer)));
			xmlBufferFree(buffer);
		}
		child = child->next;
	}
	return result;
}

static std::string GetNodeAttribute(xmlNodePtr node, const char *attr_name) {
	if (!node) {
		return "";
	}
	xmlChar *value = xmlGetProp(node, BAD_CAST attr_name);
	if (!value) {
		return "";
	}
	std::string result(reinterpret_cast<const char *>(value));
	xmlFree(value);
	return result;
}

static std::string RenderPandocInlinesToHtml(yyjson_val *inlines_val, int depth = 0) {
	if (!inlines_val || depth > 100) {
		return "";
	}
	if (yyjson_is_str(inlines_val)) {
		return XMLUtils::HTMLEscape(std::string(yyjson_get_str(inlines_val), yyjson_get_len(inlines_val)));
	}
	if (!yyjson_is_arr(inlines_val)) {
		return "";
	}

	std::stringstream result;
	size_t idx, max;
	yyjson_val *item;
	yyjson_arr_foreach(inlines_val, idx, max, item) {
		if (!yyjson_is_obj(item)) {
			continue;
		}
		yyjson_val *t_val = yyjson_obj_get(item, "t");
		if (!t_val || !yyjson_is_str(t_val)) {
			continue;
		}
		const char *type = yyjson_get_str(t_val);
		yyjson_val *c_val = yyjson_obj_get(item, "c");

		if (strcmp(type, "Str") == 0) {
			if (c_val && yyjson_is_str(c_val)) {
				result << XMLUtils::HTMLEscape(std::string(yyjson_get_str(c_val), yyjson_get_len(c_val)));
			}
		} else if (strcmp(type, "Space") == 0) {
			result << " ";
		} else if (strcmp(type, "SoftBreak") == 0) {
			result << "\n";
		} else if (strcmp(type, "LineBreak") == 0) {
			result << "<br>";
		} else if (strcmp(type, "Strong") == 0) {
			result << "<strong>" << RenderPandocInlinesToHtml(c_val, depth + 1) << "</strong>";
		} else if (strcmp(type, "Emph") == 0) {
			result << "<em>" << RenderPandocInlinesToHtml(c_val, depth + 1) << "</em>";
		} else if (strcmp(type, "Strikeout") == 0) {
			result << "<del>" << RenderPandocInlinesToHtml(c_val, depth + 1) << "</del>";
		} else if (strcmp(type, "Superscript") == 0) {
			result << "<sup>" << RenderPandocInlinesToHtml(c_val, depth + 1) << "</sup>";
		} else if (strcmp(type, "Subscript") == 0) {
			result << "<sub>" << RenderPandocInlinesToHtml(c_val, depth + 1) << "</sub>";
		} else if (strcmp(type, "Code") == 0) {
			if (c_val && yyjson_is_arr(c_val) && yyjson_arr_size(c_val) >= 2) {
				yyjson_val *code_val = yyjson_arr_get(c_val, 1);
				if (code_val && yyjson_is_str(code_val)) {
					result << "<code>"
					       << XMLUtils::HTMLEscape(std::string(yyjson_get_str(code_val), yyjson_get_len(code_val)))
					       << "</code>";
				}
			}
		} else if (strcmp(type, "Link") == 0) {
			if (c_val && yyjson_is_arr(c_val) && yyjson_arr_size(c_val) >= 3) {
				yyjson_val *inlines = yyjson_arr_get(c_val, 1);
				yyjson_val *target = yyjson_arr_get(c_val, 2);
				std::string link_text = RenderPandocInlinesToHtml(inlines, depth + 1);
				std::string url, title;
				if (target && yyjson_is_arr(target)) {
					if (yyjson_arr_size(target) >= 1) {
						yyjson_val *u = yyjson_arr_get(target, 0);
						if (u && yyjson_is_str(u)) {
							url = std::string(yyjson_get_str(u), yyjson_get_len(u));
						}
					}
					if (yyjson_arr_size(target) >= 2) {
						yyjson_val *t = yyjson_arr_get(target, 1);
						if (t && yyjson_is_str(t)) {
							title = std::string(yyjson_get_str(t), yyjson_get_len(t));
						}
					}
				}
				result << "<a href=\"" << XMLUtils::HTMLEscape(url) << "\"";
				if (!title.empty()) {
					result << " title=\"" << XMLUtils::HTMLEscape(title) << "\"";
				}
				result << ">" << link_text << "</a>";
			}
		}
	}
	return result.str();
}

static std::string RenderPandocCellToHtml(yyjson_val *cell_val, int depth = 0) {
	if (!cell_val || depth > 100) {
		return "";
	}
	if (yyjson_is_arr(cell_val)) {
		std::stringstream result;
		size_t idx, max;
		yyjson_val *block;
		yyjson_arr_foreach(cell_val, idx, max, block) {
			if (yyjson_is_obj(block)) {
				yyjson_val *t_val = yyjson_obj_get(block, "t");
				if (t_val && yyjson_is_str(t_val)) {
					const char *t = yyjson_get_str(t_val);
					if (strcmp(t, "Plain") == 0 || strcmp(t, "Para") == 0) {
						yyjson_val *c = yyjson_obj_get(block, "c");
						result << RenderPandocInlinesToHtml(c, depth + 1);
					}
				}
			}
		}
		return result.str();
	}
	return RenderPandocInlinesToHtml(cell_val, depth);
}

static std::string PandocTableToHtml(const std::string &json, const std::string &open_attrs,
                                     const std::string &caption) {
	std::stringstream html;
	html << "<table" << open_attrs << ">";
	if (!caption.empty()) {
		html << "<caption>" << XMLUtils::HTMLEscape(caption) << "</caption>";
	}

	yyjson_doc *doc = yyjson_read(json.c_str(), json.size(), 0);
	if (!doc) {
		html << "</table>";
		return html.str();
	}

	yyjson_val *root = yyjson_doc_get_root(doc);
	if (!yyjson_is_arr(root) || yyjson_arr_size(root) < 5) {
		yyjson_doc_free(doc);
		html << "</table>";
		return html.str();
	}

	std::vector<std::string> alignments;
	yyjson_val *aligns_val = yyjson_arr_get(root, 1);
	if (aligns_val && yyjson_is_arr(aligns_val)) {
		size_t idx, max;
		yyjson_val *a;
		yyjson_arr_foreach(aligns_val, idx, max, a) {
			if (yyjson_is_obj(a)) {
				yyjson_val *t = yyjson_obj_get(a, "t");
				if (t && yyjson_is_str(t)) {
					alignments.emplace_back(yyjson_get_str(t), yyjson_get_len(t));
				}
			}
		}
	}

	auto get_align_style = [&](size_t col_idx) -> std::string {
		if (col_idx < alignments.size()) {
			if (alignments[col_idx] == "AlignLeft") {
				return " style=\"text-align: left;\"";
			}
			if (alignments[col_idx] == "AlignRight") {
				return " style=\"text-align: right;\"";
			}
			if (alignments[col_idx] == "AlignCenter") {
				return " style=\"text-align: center;\"";
			}
		}
		return "";
	};

	yyjson_val *headers_val = yyjson_arr_get(root, 3);
	if (headers_val && yyjson_is_arr(headers_val) && yyjson_arr_size(headers_val) > 0) {
		html << "<thead><tr>";
		size_t col_idx = 0;
		size_t idx, max;
		yyjson_val *cell;
		yyjson_arr_foreach(headers_val, idx, max, cell) {
			html << "<th" << get_align_style(col_idx) << ">" << RenderPandocCellToHtml(cell) << "</th>";
			col_idx++;
		}
		html << "</tr></thead>";
	}

	yyjson_val *rows_val = yyjson_arr_get(root, 4);
	if (rows_val && yyjson_is_arr(rows_val)) {
		html << "<tbody>";
		size_t r_idx, r_max;
		yyjson_val *row;
		yyjson_arr_foreach(rows_val, r_idx, r_max, row) {
			if (yyjson_is_arr(row)) {
				html << "<tr>";
				size_t col_idx = 0;
				size_t c_idx, c_max;
				yyjson_val *cell;
				yyjson_arr_foreach(row, c_idx, c_max, cell) {
					html << "<td" << get_align_style(col_idx) << ">" << RenderPandocCellToHtml(cell) << "</td>";
					col_idx++;
				}
				html << "</tr>";
			}
		}
		html << "</tbody>";
	}

	html << "</table>";
	yyjson_doc_free(doc);
	return html.str();
}

static std::string TableJsonToHtml(const std::string &json, const std::string &open_attrs, bool sections,
                                   const std::string &caption) {
	size_t first_char = json.find_first_not_of(" \t\n\r");
	if (first_char != std::string::npos && json[first_char] == '[') {
		return PandocTableToHtml(json, open_attrs, caption);
	}

	yyjson_doc *doc = yyjson_read(json.c_str(), json.size(), 0);
	if (!doc) {
		return "<table></table>";
	}

	yyjson_val *root = yyjson_doc_get_root(doc);
	if (!yyjson_is_obj(root)) {
		yyjson_doc_free(doc);
		return "<table></table>";
	}

	std::stringstream html;
	html << "<table" << open_attrs << ">";
	if (!caption.empty()) {
		html << "<caption>" << XMLUtils::HTMLEscape(caption) << "</caption>";
	}

	yyjson_val *headers_val = yyjson_obj_get(root, "headers");
	if (headers_val && yyjson_is_arr(headers_val) && yyjson_arr_size(headers_val) > 0) {
		html << (sections ? "<thead><tr>" : "<tr>");
		size_t idx, max;
		yyjson_val *h;
		yyjson_arr_foreach(headers_val, idx, max, h) {
			if (yyjson_is_str(h)) {
				html << "<th>" << XMLUtils::HTMLEscape(std::string(yyjson_get_str(h), yyjson_get_len(h))) << "</th>";
			}
		}
		html << (sections ? "</tr></thead>" : "</tr>");
	}

	yyjson_val *rows_val = yyjson_obj_get(root, "rows");
	if (rows_val && yyjson_is_arr(rows_val)) {
		if (sections) {
			html << "<tbody>";
		}
		size_t r_idx, r_max;
		yyjson_val *row;
		yyjson_arr_foreach(rows_val, r_idx, r_max, row) {
			if (yyjson_is_arr(row)) {
				html << "<tr>";
				size_t c_idx, c_max;
				yyjson_val *cell;
				yyjson_arr_foreach(row, c_idx, c_max, cell) {
					if (yyjson_is_str(cell)) {
						html << "<td>" << XMLUtils::HTMLEscape(std::string(yyjson_get_str(cell), yyjson_get_len(cell)))
						     << "</td>";
					}
				}
				html << "</tr>";
			}
		}
		if (sections) {
			html << "</tbody>";
		}
	}

	yyjson_val *footers_val = yyjson_obj_get(root, "footers");
	if (footers_val && yyjson_is_arr(footers_val) && yyjson_arr_size(footers_val) > 0) {
		html << "<tfoot>";
		size_t r_idx, r_max;
		yyjson_val *row;
		yyjson_arr_foreach(footers_val, r_idx, r_max, row) {
			if (yyjson_is_arr(row)) {
				html << "<tr>";
				size_t c_idx, c_max;
				yyjson_val *cell;
				yyjson_arr_foreach(row, c_idx, c_max, cell) {
					if (yyjson_is_str(cell)) {
						html << "<td>" << XMLUtils::HTMLEscape(std::string(yyjson_get_str(cell), yyjson_get_len(cell)))
						     << "</td>";
					}
				}
				html << "</tr>";
			}
		}
		html << "</tfoot>";
	}

	html << "</table>";
	yyjson_doc_free(doc);
	return html.str();
}

// Append a cell's text, with a space where a browser starts a new line: at <br> and around a block child.
static void AccumulateCellText(xmlNodePtr node, std::string &result, bool skip_tables = false) {
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) {
			if (child->content) {
				result += reinterpret_cast<const char *>(child->content);
			}
		} else if (child->type == XML_ELEMENT_NODE && child->name) {
			std::string tag = reinterpret_cast<const char *>(child->name);
			if (tag == "script" || tag == "style" || tag == "noscript" || tag == "template" || tag == "svg" ||
			    (skip_tables && tag == "table")) {
				continue;
			}
			bool breaks_line = tag == "br" || tag == "div" || IsBlockLevelTag(tag);
			if (breaks_line) {
				result += ' ';
			}
			AccumulateCellText(child, result, skip_tables);
			if (breaks_line) {
				result += ' ';
			}
		}
	}
}

// A cell is one line of text: a line break becomes one space, whitespace runs collapse, and the edges are
// trimmed. GetNodeTextContent gave "xy" for "x<br>y". A "\n" separator would end the row in a markdown table.
// `skip_tables` leaves out nested <table> text; a <caption> uses it (#274).
static std::string GetCellText(xmlNodePtr cell, bool skip_tables) {
	std::string raw;
	AccumulateCellText(cell, raw, skip_tables);
	std::string result;
	bool pending_space = false;
	for (char c : raw) {
		if (XMLUtils::IsHTMLWhitespace(c)) {
			pending_space = !result.empty();
			continue;
		}
		if (pending_space) {
			result += ' ';
			pending_space = false;
		}
		result += c;
	}
	return result;
}

// colspan / rowspan as the HTML "rules for parsing non-negative integers" read them:
// leading whitespace, an optional '+', then digits; anything else is 1. Clamped to the
// HTML limits (colspan 1000, rowspan 65534) so a hostile span cannot ask for millions of
// cells. A value of 0 is `zero_as`: 1 for colspan, and for rowspan the maximum, because
// HTML's rowspan="0" spans the rest of the row group (the grid ends spans there).
static int32_t TableSpan(xmlNodePtr cell, const char *name, int32_t max, int32_t zero_as = 1) {
	std::string raw = GetNodeAttribute(cell, name);
	size_t i = 0;
	while (i < raw.size() && XMLUtils::IsHTMLWhitespace(raw[i])) {
		i++;
	}
	if (i < raw.size() && raw[i] == '+') {
		i++;
	}
	int64_t value = 0;
	bool any = false;
	for (; i < raw.size() && raw[i] >= '0' && raw[i] <= '9'; i++) {
		any = true;
		value = value * 10 + (raw[i] - '0');
		if (value > max) {
			return max;
		}
	}
	if (!any) {
		return 1;
	}
	return value == 0 ? zero_as : static_cast<int32_t>(value);
}

static bool IsTableCell(xmlNodePtr n) {
	return n->type == XML_ELEMENT_NODE && n->name &&
	       (xmlStrcmp(n->name, BAD_CAST "td") == 0 || xmlStrcmp(n->name, BAD_CAST "th") == 0);
}

// GitHub #274. Lay one <tr> out on its row group's grid. A position a colspan or a
// rowspan covers is an empty cell, so every value stays under its own header:
// duck_block_table_read pads a short row only at its end, and an early span used to
// shift the rest of the row left. Empty reads back as NULL; no value is repeated.
// `pending[c]` counts the rows below that column c is still covered for. Returns an
// empty row for a <tr> with no cells.
//
// `filler_budget` bounds the empty cells one table may add: 1,000,000 plus one per real
// cell, the bound duck_block_table_read uses for its own padding. The per-cell clamps
// alone let 7 KB of spans become 60 MB of JSON (measured). Once the budget is spent,
// spans stop expanding and every pending span ends; the table stays readable, and its
// later rows may be short.
static std::vector<std::string> LayoutTableRow(xmlNodePtr tr, std::vector<int32_t> &pending, bool &all_th,
                                               size_t &filler_budget) {
	std::vector<std::string> row;
	all_th = true;
	size_t col = 0;
	bool any = false;
	auto pad = [&]() {
		if (filler_budget == 0) {
			std::fill(pending.begin(), pending.end(), 0);
			return false;
		}
		filler_budget--;
		row.emplace_back();
		return true;
	};
	for (xmlNodePtr cell = tr->children; cell; cell = cell->next) {
		if (!IsTableCell(cell)) {
			continue;
		}
		while (col < pending.size() && pending[col] > 0 && pad()) {
			pending[col]--;
			col++;
		}
		any = true;
		filler_budget++;
		all_th = all_th && xmlStrcmp(cell->name, BAD_CAST "th") == 0;
		int32_t colspan = TableSpan(cell, "colspan", 1000);
		int32_t rowspan = TableSpan(cell, "rowspan", 65534, 65534);
		row.push_back(GetCellText(cell));
		size_t width = 1;
		while (width < static_cast<size_t>(colspan) && pad()) {
			width++;
		}
		if (filler_budget == 0) {
			rowspan = 1;
		}
		if (pending.size() < col + width) {
			pending.resize(col + width, 0);
		}
		for (size_t c = col; c < col + width; c++) {
			pending[c] = rowspan - 1;
		}
		col += width;
	}
	if (!any) {
		// A <tr> with no cells is a row every pending span covers: it still uses up one
		// row of each, or the next row would shift right. It emits nothing.
		for (auto &p : pending) {
			if (p > 0) {
				p--;
			}
		}
		return row;
	}
	// Columns past the last cell that a span from above still covers.
	size_t last = pending.size();
	while (last > col && pending[last - 1] == 0) {
		last--;
	}
	for (; col < last; col++) {
		bool covered = pending[col] > 0;
		if (!pad()) {
			break;
		}
		if (covered) {
			pending[col]--;
		}
	}
	return row;
}

static std::string TableToJson(xmlNodePtr node) {
	std::vector<std::string> headers;
	std::vector<std::vector<std::string>> rows;
	std::vector<std::vector<std::string>> footers;
	bool saw_thead = false;
	size_t filler_budget = 1000000;

	// Each row group (<thead>, each <tbody>, <tfoot>, a run of bare <tr>) has its own
	// grid: an HTML row span ends at its group's end.
	auto each_row = [](xmlNodePtr group, const std::function<void(xmlNodePtr)> &fn) {
		for (xmlNodePtr tr = group->children; tr; tr = tr->next) {
			if (tr->type == XML_ELEMENT_NODE && tr->name && xmlStrcmp(tr->name, BAD_CAST "tr") == 0) {
				fn(tr);
			}
		}
	};
	// Without <thead>, a first body row is the header row only when every cell is <th>. Any other row is data.
	auto add_body_row = [&](xmlNodePtr tr, std::vector<int32_t> &pending) {
		bool all_th = true;
		auto row = LayoutTableRow(tr, pending, all_th, filler_budget);
		if (row.empty()) {
			return;
		}
		if (!saw_thead && headers.empty() && rows.empty() && all_th) {
			headers = std::move(row);
		} else {
			rows.push_back(std::move(row));
		}
	};

	std::vector<int32_t> bare_pending;
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type != XML_ELEMENT_NODE || !child->name) {
			continue;
		}
		if (xmlStrcmp(child->name, BAD_CAST "tr") == 0) {
			add_body_row(child, bare_pending);
			continue;
		}
		bool row_group = xmlStrcmp(child->name, BAD_CAST "thead") == 0 ||
		                 xmlStrcmp(child->name, BAD_CAST "tbody") == 0 || xmlStrcmp(child->name, BAD_CAST "tfoot") == 0;
		if (!row_group) {
			continue;
		}
		// A row group ends the loose rows before it, and their spans.
		bare_pending.clear();
		std::vector<int32_t> pending;
		if (xmlStrcmp(child->name, BAD_CAST "thead") == 0) {
			saw_thead = true;
			// The first row of <thead> is the header row.
			bool taken = false;
			each_row(child, [&](xmlNodePtr tr) {
				if (!taken) {
					bool all_th = true;
					headers = LayoutTableRow(tr, pending, all_th, filler_budget);
					taken = true;
				}
			});
		} else if (xmlStrcmp(child->name, BAD_CAST "tbody") == 0) {
			each_row(child, [&](xmlNodePtr tr) { add_body_row(tr, pending); });
		} else if (xmlStrcmp(child->name, BAD_CAST "tfoot") == 0) {
			each_row(child, [&](xmlNodePtr tr) {
				bool all_th = true;
				auto row = LayoutTableRow(tr, pending, all_th, filler_budget);
				if (!row.empty()) {
					footers.push_back(std::move(row));
				}
			});
		}
	}

	yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
	yyjson_mut_val *root = yyjson_mut_obj(doc);
	yyjson_mut_doc_set_root(doc, root);

	yyjson_mut_val *h_arr = yyjson_mut_arr(doc);
	for (const auto &h : headers) {
		yyjson_mut_arr_add_strncpy(doc, h_arr, h.data(), h.size());
	}
	yyjson_mut_obj_add_val(doc, root, "headers", h_arr);

	yyjson_mut_val *r_arr = yyjson_mut_arr(doc);
	for (const auto &r : rows) {
		yyjson_mut_val *row_val = yyjson_mut_arr(doc);
		for (const auto &cell : r) {
			yyjson_mut_arr_add_strncpy(doc, row_val, cell.data(), cell.size());
		}
		yyjson_mut_arr_add_val(r_arr, row_val);
	}
	yyjson_mut_obj_add_val(doc, root, "rows", r_arr);

	if (!footers.empty()) {
		yyjson_mut_val *f_arr = yyjson_mut_arr(doc);
		for (const auto &f : footers) {
			yyjson_mut_val *row_val = yyjson_mut_arr(doc);
			for (const auto &cell : f) {
				yyjson_mut_arr_add_strncpy(doc, row_val, cell.data(), cell.size());
			}
			yyjson_mut_arr_add_val(f_arr, row_val);
		}
		yyjson_mut_obj_add_val(doc, root, "footers", f_arr);
	}

	size_t len = 0;
	char *json = yyjson_mut_write(doc, 0, &len);
	std::string res(json ? json : "{\"headers\":[],\"rows\":[]}", len);
	if (json) {
		free(json);
	}
	yyjson_mut_doc_free(doc);
	return res;
}

static bool ContentContainsTags(const std::string &content) {
	// Simple check for HTML tags
	return content.find('<') != std::string::npos && content.find('>') != std::string::npos;
}

} // namespace duckdb
