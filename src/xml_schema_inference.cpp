#include "xml_schema_inference.hpp"
#include "xml_types.hpp"
#include "xml_numeric_lexeme.hpp"
#include "duckdb_compat.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/cast_rules.hpp"
#include "duckdb/function/scalar/strftime_format.hpp"
#include "duckdb/main/config.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <regex>
#include <unordered_set>
#include <libxml/xpath.h>

namespace duckdb {

static bool IsNullString(const std::string &text, const XMLSchemaOptions &options) {
	for (const auto &ns : options.null_strings) {
		if (text == ns) {
			return true;
		}
	}
	return false;
}

// Helper: Strip namespace prefix from element name
std::string XMLSchemaInference::StripNamespacePrefix(const std::string &name) {
	size_t colon_pos = name.find(':');
	if (colon_pos != std::string::npos) {
		return name.substr(colon_pos + 1);
	}
	return name;
}

namespace {

// A name inside a node's own storage, so grouping children doesn't allocate per child. Names compare
// without case: DuckDB struct field names must be unique without case, and WriteStructFromNode reads
// a field from children of either case, so <a> and <A> are one field (issue #257).
struct NameRef {
	const char *data;
	size_t size;

	bool operator==(const NameRef &other) const {
		return size == other.size && StringUtil::CIEquals(data, size, other.data, other.size);
	}
};

struct NameRefHash {
	size_t operator()(const NameRef &name) const {
		return StringUtil::CIHash(name.data, name.size);
	}
};

} // namespace

XMLSchemaInference::ChildGroups XMLSchemaInference::GroupChildElements(const std::vector<xmlNodePtr> &instances,
                                                                       const XMLSchemaOptions &options) {
	ChildGroups groups;
	bool strip = options.namespaces == "strip";
	std::unordered_map<NameRef, idx_t, NameRefHash> index;
	std::vector<idx_t> last_instance;
	std::vector<int> count_in_instance;
	for (idx_t i = 0; i < instances.size(); i++) {
		for (xmlNodePtr child = instances[i]->children; child; child = child->next) {
			if (child->type != XML_ELEMENT_NODE) {
				continue;
			}
			const char *name = (const char *)child->name;
			if (strip) {
				const char *colon = strchr(name, ':');
				if (colon) {
					name = colon + 1;
				}
			}
			NameRef key {name, strlen(name)};
			auto entry = index.find(key);
			idx_t group;
			if (entry == index.end()) {
				group = groups.names.size();
				index.emplace(key, group);
				groups.names.emplace_back(key.data, key.size);
				groups.nodes.emplace_back();
				groups.max_counts.push_back(0);
				last_instance.push_back(i);
				count_in_instance.push_back(0);
			} else {
				group = entry->second;
			}
			if (last_instance[group] != i) {
				last_instance[group] = i;
				count_in_instance[group] = 0;
			}
			groups.max_counts[group] = std::max(groups.max_counts[group], ++count_in_instance[group]);
			groups.nodes[group].push_back(child);
		}
	}
	return groups;
}

std::vector<XMLColumnInfo> XMLSchemaInference::InferSchema(const std::string &xml_content,
                                                           const XMLSchemaOptions &options, RecordMatchReport *report) {
	auto columns = InferSchemaForMerge(xml_content, options, report);
	ResolveUnknownTypes(columns);
	return columns;
}

std::vector<XMLColumnInfo> XMLSchemaInference::InferSchemaForMerge(const std::string &xml_content,
                                                                   const XMLSchemaOptions &options,
                                                                   RecordMatchReport *report, const char *url) {
	// Parse document using appropriate parser based on opaque type name
	// HTML mode uses libxml2's HTML parser which handles malformed content better
	bool is_html = (options.opaque_type_name == "HTML");
	XMLDocRAII doc(xml_content, is_html, options.html_input, nullptr, url);
	return InferSchemaFromDocument(doc, options, report);
}

std::vector<XMLColumnInfo> XMLSchemaInference::InferSchemaFromDocument(XMLDocRAII &doc, const XMLSchemaOptions &options,
                                                                       RecordMatchReport *report) {
	std::vector<XMLColumnInfo> columns;
	// A document without records contributes no columns. Callers fall back to the opaque column.
	if (!doc.IsValid()) {
		return columns;
	}

	ApplyXsiNil(doc.doc);
	xmlNodePtr root = xmlDocGetRootElement(doc.doc);
	if (!root) {
		return columns;
	}

	// Phase 1: Identify Record Elements
	// At max_depth = 0: root is the only record
	// At max_depth >= 1: children of root are records
	std::vector<xmlNodePtr> record_elements = IdentifyRecordElements(doc, root, options);

	if (report) {
		report->matched = !record_elements.empty();
		report->root_name = (root->ns && root->ns->prefix ? std::string((const char *)root->ns->prefix) + ":" : "") +
		                    (const char *)root->name;
		if (root->ns && !root->ns->prefix && root->ns->href) {
			report->root_default_namespace = (const char *)root->ns->href;
		}
	}
	if (record_elements.empty()) {
		return columns;
	}

	// Calculate effective depth with safety cap
	int effective_depth = options.max_depth;
	if (effective_depth > 20 || effective_depth < 0) {
		effective_depth = 20;
	}

	// Calculate remaining depth for column introspection:
	// max_depth=0: root is record (depth 0), columns at depth 1, remaining = 0-1 = -1 (no depth to introspect)
	// max_depth=1: children are records (depth 1), columns at depth 2, remaining = 1-2 = -1 (no depth to introspect)
	// max_depth=2: children are records (depth 1), columns at depth 2, remaining = 2-2 = 0 (can see columns but nested
	// become XML) max_depth=3: children are records (depth 1), columns at depth 2, remaining = 3-2 = 1 (can introspect
	// 1 level deep)
	int remaining_depth = effective_depth - 2;

	// If remaining_depth < 0, we don't have depth budget to look inside records
	// Return a single column with the record element name, typed as opaque (XML or HTML)
	if (remaining_depth < 0) {
		std::string record_name = (const char *)record_elements[0]->name;
		if (options.namespaces == "strip") {
			record_name = StripNamespacePrefix(record_name);
		}
		columns.emplace_back(record_name, XMLTypes::OpaqueType(options.opaque_type_name), false, "", 1.0);
		return columns;
	}

	// Phase 2: Identify Columns (immediate children of records)
	auto column_list = IdentifyColumns(record_elements, options);

	// Phase 3: Infer Type for each column
	std::string record_local_name = StripNamespacePrefix((const char *)record_elements[0]->name);
	for (auto &col_analysis : column_list) {
		if (!options.force_list.empty()) {
			col_analysis.ancestors.push_back(record_local_name);
		}
		std::string winning_fmt;
		LogicalType col_type = InferColumnType(col_analysis, remaining_depth, options, winning_fmt);

		double confidence = static_cast<double>(col_analysis.occurrence_count) / record_elements.size();
		XMLColumnInfo col_info(col_analysis.name, col_type, col_analysis.is_attribute, "", confidence);
		col_info.winning_datetime_format = winning_fmt;
		if (col_type.id() == LogicalTypeId::BIGINT) {
			col_info.integers_fit_double = SampledIntegersFitDouble(col_analysis, options);
		}
		columns.push_back(std::move(col_info));
	}

	// Ensure we have at least some columns
	if (columns.empty()) {
		columns.emplace_back("content", LogicalType::VARCHAR, false, "", 1.0);
	}

	return columns;
}

// The first element in document order whose local name is root_element (issue #323); "prefix:name" also needs
// that prefix. Streaming matches the same way (xml_sax_reader.cpp). Raises when nothing matches.
static xmlNodePtr FindRootElementNode(xmlNodePtr node, const std::string &local, const std::string &prefix) {
	if (xmlStrEqual(node->name, reinterpret_cast<const xmlChar *>(local.c_str())) &&
	    (prefix.empty() ||
	     (node->ns && node->ns->prefix && prefix == reinterpret_cast<const char *>(node->ns->prefix)))) {
		return node;
	}
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			if (auto found = FindRootElementNode(child, local, prefix)) {
				return found;
			}
		}
	}
	return nullptr;
}

static xmlNodePtr FindRootElement(xmlNodePtr doc_root, const std::string &root_element) {
	auto colon = root_element.find(':');
	auto found = colon == std::string::npos
	                 ? FindRootElementNode(doc_root, root_element, "")
	                 : FindRootElementNode(doc_root, root_element.substr(colon + 1), root_element.substr(0, colon));
	if (!found) {
		// A parse from a file keeps its path as the document URL, so a multi-file read can name the file
		const char *url = doc_root->doc ? reinterpret_cast<const char *>(doc_root->doc->URL) : nullptr;
		if (url && *url) {
			throw InvalidInputException("root_element '%s' matched no element in \"%s\".", root_element, url);
		}
		throw InvalidInputException("root_element '%s' matched no element in the document.", root_element);
	}
	return found;
}

// Phase 1: Identify Record Elements
static void CollectElementsByLocalName(xmlNodePtr node, const xmlChar *name, std::vector<xmlNodePtr> &out) {
	if (xmlStrEqual(node->name, name)) {
		// A match inside a match stays part of its outer record, as in streaming (xml_sax_reader.cpp)
		out.push_back(node);
		return;
	}
	// Elements only nest inside elements: entity references are left unexpanded, and the XPath
	// descendant axis does not enter them either.
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			CollectElementsByLocalName(child, name, out);
		}
	}
}

bool ParseRecordPath(const std::string &record_element, RecordPath &path) {
	std::string rest = record_element;
	path = RecordPath();
	if (StringUtil::StartsWith(rest, "//")) {
		path.descendant = true;
		rest = rest.substr(2);
	} else if (StringUtil::StartsWith(rest, "./")) {
		rest = rest.substr(2);
	} else if (StringUtil::StartsWith(rest, "/")) {
		rest = rest.substr(1);
	} else if (rest.find('/') == std::string::npos) {
		return false;
	}
	if (path.descendant && rest.find('/') == std::string::npos) {
		return false;
	}
	// Split drops a trailing empty piece, so `a/` would otherwise pass as `a`
	if (rest.empty() || StringUtil::EndsWith(rest, "/")) {
		return false;
	}
	for (const auto &step : StringUtil::Split(rest, '/')) {
		// A prefixed path goes to XPath, which resolves each prefix to the namespace the document binds it to
		if (step.empty() || step.find(':') != std::string::npos ||
		    xmlValidateNCName(reinterpret_cast<const xmlChar *>(step.c_str()), 0) != 0) {
			return false;
		}
		path.steps.push_back(step);
	}
	return true;
}

// Collects the outermost elements that path matches, as streaming does
static void CollectElementsByPath(xmlNodePtr node, const RecordPath &path, std::vector<const char *> &names,
                                  std::vector<xmlNodePtr> &out) {
	names.push_back(reinterpret_cast<const char *>(node->name));
	if (path.Matches(names)) {
		out.push_back(node);
	} else if (path.descendant || names.size() < path.steps.size()) {
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				CollectElementsByPath(child, path, names, out);
			}
		}
	}
	names.pop_back();
}

// Resolve record_element to its nodes in document order. A bare tag, or `//tag`, matches by local
// name regardless of namespace: the outermost nodes of //*[local-name()='tag'], found by walking the
// tree instead of calling local-name() on every node. A path of element names matches the same way
// at each step. Anything else is evaluated as XPath from the document. A tag that cannot sit inside
// that XPath literal (a quote or NUL) still goes to XPath, which rejects it.
static std::vector<xmlNodePtr> FindRecordElements(XMLDocRAII &doc, const std::string &record_element) {
	auto is_simple = [](const std::string &tag) {
		return tag.find_first_of("/[@") == std::string::npos;
	};
	std::string xpath_expr = record_element;
	std::string tag;
	bool simple = false;
	if (is_simple(record_element)) {
		tag = record_element;
		simple = true;
	} else if (record_element.substr(0, 2) == "//" && is_simple(record_element.substr(2))) {
		tag = record_element.substr(2);
		simple = true;
	}
	if (simple) {
		if (tag.find_first_of(std::string("'\0", 2)) == std::string::npos) {
			std::vector<xmlNodePtr> nodes;
			xmlNodePtr root = xmlDocGetRootElement(doc.doc);
			if (root) {
				CollectElementsByLocalName(root, BAD_CAST tag.c_str(), nodes);
			}
			return nodes;
		}
		xpath_expr = "//*[local-name()='" + tag + "']";
	}

	std::vector<xmlNodePtr> nodes;
	RecordPath path;
	if (!simple && ParseRecordPath(record_element, path)) {
		xmlNodePtr root = xmlDocGetRootElement(doc.doc);
		if (root) {
			std::vector<const char *> names;
			CollectElementsByPath(root, path, names, nodes);
		}
		return nodes;
	}
	// A relative expression starts from the document, so `root/item` reads as `/root/item`
	if (doc.xpath_ctx) {
		doc.xpath_ctx->node = reinterpret_cast<xmlNodePtr>(doc.doc);
	}
	xmlXPathObjectPtr xpath_obj = EvalXPathChecked(doc.xpath_ctx, xpath_expr);
	if (xpath_obj && xpath_obj->nodesetval) {
		for (int i = 0; i < xpath_obj->nodesetval->nodeNr; i++) {
			nodes.push_back(xpath_obj->nodesetval->nodeTab[i]);
		}
	}
	if (xpath_obj) {
		xmlXPathFreeObject(xpath_obj);
	}
	return nodes;
}

std::vector<xmlNodePtr> XMLSchemaInference::IdentifyRecordElements(XMLDocRAII &doc, xmlNodePtr root,
                                                                   const XMLSchemaOptions &options) {
	std::vector<xmlNodePtr> record_elements;

	// Special case: max_depth=0 means root itself is the only record
	int effective_depth = options.max_depth;
	if (effective_depth > 20 || effective_depth < 0) {
		effective_depth = 20; // Safety cap
	}

	if (effective_depth == 0) {
		record_elements.push_back(root);
		return record_elements;
	}

	// If record_element is specified, use XPath to find those elements
	if (!options.record_element.empty()) {
		record_elements = FindRecordElements(doc, options.record_element);
	}
	// If a specific root element is specified, find it
	else if (!options.root_element.empty()) {
		root = FindRootElement(root, options.root_element);

		// Collect immediate children of the specified root
		for (xmlNodePtr child = root->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				record_elements.push_back(child);
			}
		}
	}
	// Auto-detect: use deterministic hierarchy (root → rows → columns → nested)
	else {
		// Default behavior: immediate children of root are row-level elements
		for (xmlNodePtr child = root->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				record_elements.push_back(child);
			}
		}
	}

	return record_elements;
}

// Phase 2: Identify Columns
// Columns are returned in first-seen document order (attributes of a record before its child
// elements) so the inferred top-level column order is deterministic.
std::vector<ColumnAnalysis> XMLSchemaInference::IdentifyColumns(const std::vector<xmlNodePtr> &record_elements,
                                                                const XMLSchemaOptions &options) {
	std::vector<ColumnAnalysis> columns;
	std::unordered_map<std::string, size_t> column_index;
	// libxml2 interns element and attribute names in the document's dictionary, so one name pointer always
	// spells one name. Looking a column up by that pointer skips building and hashing a string for every
	// child of every record, which was most of this function's time on a large file (#291).
	std::unordered_map<const xmlChar *, size_t> element_by_name;
	std::unordered_map<const xmlChar *, size_t> attribute_by_name;
	// Per column: the last record it was seen in, and how often in that record (an attribute cannot repeat)
	std::vector<idx_t> last_record;
	std::vector<int> count_in_record;
	const bool strip = options.namespaces == "strip";
	const bool keep_attributes = options.attr_mode != "discard";
	const bool prefixed = options.attr_mode == "prefixed";

	// Attributes and elements are keyed apart, so <row id="r1"><id>5</id> keeps both values; a clash
	// is renamed below. '\x01' cannot occur in an XML name.
	auto get_column = [&](const std::string &column_name, bool is_attribute) -> size_t {
		std::string key = is_attribute ? "\x01" + column_name : column_name;
		auto it = column_index.find(key);
		if (it == column_index.end()) {
			it = column_index.emplace(key, columns.size()).first;
			columns.emplace_back(column_name, is_attribute);
			last_record.push_back(DConstants::INVALID_INDEX);
			count_in_record.push_back(0);
		}
		return it->second;
	};

	for (idx_t record_idx = 0; record_idx < record_elements.size(); record_idx++) {
		xmlNodePtr record = record_elements[record_idx];

		// 1. Extract attributes from the record element itself
		if (keep_attributes) {
			for (xmlAttrPtr attr = record->properties; attr; attr = attr->next) {
				if (!attr->name) {
					continue;
				}
				size_t col_idx;
				auto cached = attribute_by_name.find(attr->name);
				if (cached != attribute_by_name.end()) {
					col_idx = cached->second;
				} else {
					// "prefixed" mode prepends attr_prefix; "columns" mode uses the attribute name directly
					std::string attr_name((const char *)attr->name);
					col_idx = get_column(prefixed ? options.attr_prefix + attr_name : attr_name, true);
					attribute_by_name.emplace(attr->name, col_idx);
				}
				auto &col = columns[col_idx];
				col.instances.push_back(record); // Store record node for attribute access
				col.occurrence_count++;
			}
		}

		// 2. Extract child elements (these become columns)
		// IMPORTANT: Only look at immediate children, do NOT recurse
		for (xmlNodePtr child = record->children; child; child = child->next) {
			if (child->type != XML_ELEMENT_NODE) {
				continue;
			}
			size_t col_idx;
			auto cached = element_by_name.find(child->name);
			if (cached != element_by_name.end()) {
				col_idx = cached->second;
			} else {
				std::string element_name((const char *)child->name);
				if (strip) {
					element_name = StripNamespacePrefix(element_name);
				}
				col_idx = get_column(element_name, false);
				element_by_name.emplace(child->name, col_idx);
			}
			auto &col = columns[col_idx];
			col.instances.push_back(child);
			col.occurrence_count++;
			// Visiting the instance here, in document order, costs far less than a later pass per column
			if (!col.any_element_children) {
				for (xmlNodePtr grandchild = child->children; grandchild; grandchild = grandchild->next) {
					if (grandchild->type == XML_ELEMENT_NODE) {
						col.any_element_children = true;
						break;
					}
				}
			}
			col.any_attributes = col.any_attributes || child->properties != nullptr;
			if (last_record[col_idx] != record_idx) {
				last_record[col_idx] = record_idx;
				count_in_record[col_idx] = 0;
			}
			if (++count_in_record[col_idx] > 1) {
				col.repeats_in_record = true;
			}
		}
	}

	// An attribute column's instances are its records, which the flags above do not describe
	for (auto &col : columns) {
		col.instance_flags_known = !col.is_attribute;
	}

	// attr_mode='columns' names an attribute column after the attribute. When a child element has the
	// same name, the attribute column takes attr_prefix instead ('@id' beside 'id'), as in 'prefixed'.
	if (options.attr_mode == "columns" && !options.attr_prefix.empty()) {
		for (auto &col : columns) {
			if (col.is_attribute && column_index.count(col.name)) {
				col.name = options.attr_prefix + col.name;
			}
		}
	}

	return columns;
}

// Parses one force_list entry as the user wrote it. A bare name matches at any depth, as it did
// before paths existed.
static ForceListPattern ParseForceListEntry(const std::string &entry) {
	ForceListPattern pattern;
	std::string rest = entry;
	if (StringUtil::StartsWith(rest, "//")) {
		pattern.descendant = true;
		rest = rest.substr(2);
	} else if (StringUtil::StartsWith(rest, "./")) {
		rest = rest.substr(2);
	} else if (StringUtil::StartsWith(rest, "/")) {
		throw BinderException("force_list path '%s' is absolute. Paths are relative to the record element, "
		                      "e.g. 'parent/child', or use '//child' to match at any depth",
		                      entry);
	} else {
		pattern.descendant = rest.find('/') == std::string::npos;
	}
	for (const auto &step : StringUtil::Split(rest, '/')) {
		if (step.empty() || xmlValidateQName(reinterpret_cast<const xmlChar *>(step.c_str()), 0) != 0) {
			throw BinderException("force_list path '%s' is not supported. Use element names separated by '/', "
			                      "optionally prefixed with '//' to match at any depth",
			                      entry);
		}
		pattern.steps.push_back(step);
	}
	// Split drops a trailing empty piece, so `a/` would otherwise pass as `a`
	if (StringUtil::EndsWith(rest, "/") || rest.empty()) {
		throw BinderException("force_list path '%s' is not supported. Use element names separated by '/', "
		                      "optionally prefixed with '//' to match at any depth",
		                      entry);
	}
	return pattern;
}

std::vector<ForceListPattern> ParseForceList(const Value &value) {
	std::vector<std::string> entries;
	if (value.IsNull()) {
		return {};
	}
	if (value.type().id() == LogicalTypeId::LIST) {
		for (const auto &child : ListValue::GetChildren(value)) {
			if (!child.IsNull() && child.type().id() == LogicalTypeId::VARCHAR) {
				entries.push_back(StringValue::Get(child));
			}
		}
	} else {
		entries.push_back(value.ToString());
	}
	std::vector<ForceListPattern> patterns;
	for (const auto &entry : entries) {
		// An entry may itself be an XPath union (`//a | //b`)
		for (auto piece : StringUtil::Split(entry, '|')) {
			StringUtil::Trim(piece);
			if (!piece.empty()) {
				patterns.push_back(ParseForceListEntry(piece));
			}
		}
	}
	return patterns;
}

// Element names keep a namespace prefix in some modes and lose it in others, so a step matches the
// name as written or by its local part
static bool ForceListStepMatches(const std::string &step, const std::string &name) {
	if (step == name) {
		return true;
	}
	size_t colon = step.find(':');
	return colon != std::string::npos && step.compare(colon + 1, std::string::npos, name) == 0;
}

// The element's path is its ancestors (the record element first) followed by its own name. A
// relative pattern starts below the record element. A descendant pattern may include it.
static bool MatchesForceList(const std::vector<ForceListPattern> &patterns, const std::vector<std::string> &ancestors,
                             const std::string &name) {
	idx_t path_len = ancestors.size() + 1;
	auto path_at = [&](idx_t i) -> const std::string & {
		return i < ancestors.size() ? ancestors[i] : name;
	};
	for (const auto &pattern : patterns) {
		idx_t steps = pattern.steps.size();
		if (steps > path_len || (!pattern.descendant && steps != path_len - 1)) {
			continue;
		}
		idx_t offset = path_len - steps;
		bool matched = true;
		for (idx_t i = 0; i < steps && matched; i++) {
			matched = ForceListStepMatches(pattern.steps[i], path_at(offset + i));
		}
		if (matched) {
			return true;
		}
	}
	return false;
}

// Phase 3: Infer Column Type
// #102: how many element values the type sniffer inspects before locking a column's type.
// options.sample_size <= 0 means "sample every value" -> always-correct detection (the bind-time
// half of read_csv-style robustness; the runtime-widening half is tracked as #102 "C").
static size_t XmlSampleLimit(const XMLSchemaOptions &options) {
	return options.sample_size <= 0 ? static_cast<size_t>(-1) : static_cast<size_t>(options.sample_size);
}

// #102: a value that does not match the column type the sniffer inferred from the sample window.
// Under ignore_errors we emit a typed NULL (row preserved, value dropped); otherwise we raise a
// clear, actionable error. (Previously this path returned a VARCHAR Value, which then aborted with
// a generic cast error when written into the typed output column.) This is the single chokepoint a
// future read_csv-style runtime column-widening (#102 "C") would hook into.
static Value XmlUncastableValue(const std::string &text, const LogicalType &target_type,
                                const XMLSchemaOptions &options) {
	if (options.ignore_errors) {
		return Value(target_type);
	}
	if (options.sample_size <= 0) {
		// sample_size <= 0 already asks to sample every value, so don't advise a larger sample
		throw InvalidInputException("read_xml: value '%s' does not match column type %s. Set all_varchar := true, or "
		                            "set ignore_errors := true to skip such values. (issue #102)",
		                            text, target_type.ToString());
	}
	throw InvalidInputException(
	    "read_xml: value '%s' does not match column type %s, which was inferred from the first %d "
	    "sampled values. Increase sample_size (or set sample_size := -1 to sample every value), set "
	    "all_varchar := true, or set ignore_errors := true to skip such values. (issue #102)",
	    text, target_type.ToString(), options.sample_size);
}

// True when text other than whitespace sits directly under the node
static bool HasDirectText(xmlNodePtr node) {
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if ((child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) && child->content) {
			for (const xmlChar *c = child->content; *c; c++) {
				if (!std::isspace(*c)) {
					return true;
				}
			}
		}
	}
	return false;
}

std::vector<std::string> XMLSchemaInference::CollectAttributeNames(const std::vector<xmlNodePtr> &instances,
                                                                   const XMLSchemaOptions &options,
                                                                   const std::vector<std::string> &child_names) {
	std::vector<std::string> names;
	if (options.attr_mode == "discard") {
		return names;
	}
	const case_insensitive_set_t children(child_names.begin(), child_names.end());
	case_insensitive_set_t seen(child_names.begin(), child_names.end());
	for (xmlNodePtr instance : instances) {
		for (xmlAttrPtr attr = instance->properties; attr; attr = attr->next) {
			if (!attr->name) {
				continue;
			}
			std::string attr_name((const char *)attr->name);
			if (options.namespaces == "strip") {
				attr_name = StripNamespacePrefix(attr_name);
			}
			// An attribute named like a child element takes attr_prefix, so both get a field (see
			// StructFieldAttribute). With an empty attr_prefix the child's field wins.
			if (!options.attr_prefix.empty() && children.count(attr_name)) {
				attr_name = options.attr_prefix + attr_name;
			}
			if (seen.insert(attr_name).second) {
				names.push_back(attr_name);
			}
		}
	}
	return names;
}

bool XMLSchemaInference::SampledIntegersFitDouble(const ColumnAnalysis &column, const XMLSchemaOptions &options) {
	constexpr int64_t max_exact = int64_t(1) << 53;
	size_t sampled = 0;
	for (xmlNodePtr node : column.instances) {
		if (sampled >= XmlSampleLimit(options)) {
			break;
		}
		std::string text = CleanNodeText(node, options.preserve_whitespace);
		if (text.empty() || IsNullString(text, options)) {
			continue;
		}
		sampled++;
		int64_t value;
		if (!TryCast::Operation(string_t(text), value, true) || value > max_exact || value < -max_exact) {
			return false;
		}
	}
	return true;
}

LogicalType XMLSchemaInference::InferColumnType(const ColumnAnalysis &column, int remaining_depth,
                                                const XMLSchemaOptions &options, std::string &winning_datetime_format) {
	winning_datetime_format.clear();
	// Attributes are always VARCHAR (or type-detected if enabled)
	if (column.is_attribute) {
		// TODO: Could sample attribute values for type detection
		return LogicalType::VARCHAR;
	}

	// Check if this column is in force_list (should always be LIST type)
	bool force_as_list =
	    !options.force_list.empty() && MatchesForceList(options.force_list, column.ancestors, column.name);

	// Check if all instances are leaf nodes (text only, no children and no attributes)
	// Elements with attributes should be treated as complex (STRUCT), not leaf
	// But we still collect text samples from attribute-only elements for #text type inference
	bool all_leaf = true;
	std::vector<std::string> sample_values;
	std::vector<std::string> text_samples; // Text samples collected even from elements with attributes

	// The samples below matter only when every instance is a leaf. When IdentifyColumns already knows
	// whether one has a child element or an attribute, the loop can skip every instance (a child element)
	// or stop once the sample is full, instead of visiting every instance to learn those two facts.
	bool skip_instances = false;
	bool stop_when_sampled = false;
	if (column.instance_flags_known) {
		if (column.any_element_children) {
			all_leaf = false;
			skip_instances = true;
		} else {
			stop_when_sampled = true;
			all_leaf = !(options.attr_mode != "discard" && column.any_attributes);
		}
	}

	for (xmlNodePtr node : column.instances) {
		if (skip_instances || (stop_when_sampled && text_samples.size() >= XmlSampleLimit(options))) {
			break;
		}
		bool has_child_elements = false;
		bool has_attributes = false;

		// Check for child elements
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				has_child_elements = true;
				break;
			}
		}

		// Check for attributes (unless we're discarding them)
		if (!has_child_elements && options.attr_mode != "discard") {
			has_attributes = (node->properties != nullptr);
		}

		if (has_child_elements) {
			// Genuinely complex (has child elements) — no point sampling text
			all_leaf = false;
			break;
		}

		if (has_attributes) {
			// Has attributes but no children — still collect text for #text type inference
			all_leaf = false;
		}

		// Collect text content for type detection
		if (text_samples.size() < XmlSampleLimit(options)) {
			std::string text = CleanNodeText(node, options.preserve_whitespace);
			if (!text.empty() && !IsNullString(text, options)) {
				text_samples.push_back(text);
				if (!has_attributes) {
					sample_values.push_back(text);
				}
			}
		}
	}

	// If all instances are leaf nodes, check if we should return as LIST
	if (all_leaf) {
		// Every instance is empty (no text, children or attributes), so the element's type is unknown.
		// SQLNULL lets MergeXMLColumnType adopt the type another file or sibling inferred, instead of
		// a VARCHAR that would collapse a STRUCT or LIST seen elsewhere. empty_elements := 'string'
		// keeps the old behavior of treating an empty element as a string.
		bool no_evidence = text_samples.empty() && options.empty_elements != "string";
		LogicalType scalar_type =
		    no_evidence ? LogicalType::SQLNULL : InferTypeFromSamples(sample_values, options, winning_datetime_format);
		// Return as LIST if forced OR if element repeats within a record
		if (force_as_list || column.repeats_in_record) {
			return LogicalType::LIST(scalar_type);
		}
		return scalar_type;
	}

	// Mixed content: an element with element children whose instances also hold text directly (next to
	// the children, or alone in other instances). A leading text_key field keeps the element's full text,
	// which extraction reads with xmlNodeGetContent, so plain-text instances don't read as all-NULL fields.
	auto add_mixed_text_field = [&](const std::vector<std::string> &child_names, child_list_t<LogicalType> &fields) {
		std::vector<std::string> samples;
		bool has_text = false;
		for (xmlNodePtr instance : column.instances) {
			if (!HasDirectText(instance)) {
				continue;
			}
			has_text = true;
			if (samples.size() >= XmlSampleLimit(options)) {
				break;
			}
			std::string text = CleanNodeText(instance, options.preserve_whitespace);
			if (!text.empty() && !IsNullString(text, options)) {
				samples.push_back(text);
			}
		}
		if (!has_text) {
			return;
		}
		for (const auto &name : child_names) {
			if (StringUtil::CIEquals(name, options.text_key)) {
				return;
			}
		}
		std::string text_winning_fmt;
		LogicalType text_type =
		    samples.empty() ? LogicalType::VARCHAR : InferTypeFromSamples(samples, options, text_winning_fmt);
		fields.insert(fields.begin(), make_pair(CompatMakeIdentifier(options.text_key), text_type));
	};

	// Complex element - check depth limit
	if (remaining_depth <= 0) {
		// Depth limit reached - return opaque type (XML or HTML)
		if (force_as_list) {
			return LogicalType::LIST(XMLTypes::OpaqueType(options.opaque_type_name));
		}
		return XMLTypes::OpaqueType(options.opaque_type_name);
	}

	// Column repeats in a record OR forced to be list → LIST type
	if (column.repeats_in_record || force_as_list) {
		auto children = GroupChildElements(column.instances, options);

		// Build STRUCT type: first attributes, then child elements
		child_list_t<LogicalType> struct_fields;

		// 1. Add attributes from every instance as VARCHAR STRUCT fields (unless we're discarding them)
		for (const auto &attr_name : CollectAttributeNames(column.instances, options, children.names)) {
			struct_fields.push_back(make_pair(CompatMakeIdentifier(attr_name), LogicalType::VARCHAR));
		}

		// 2. If no child elements but has text content, add #text field with inferred type
		if (children.names.empty() && !struct_fields.empty()) {
			// Collect text samples from all instances for type inference
			std::vector<std::string> list_text_samples;
			for (xmlNodePtr instance : column.instances) {
				if (list_text_samples.size() >= XmlSampleLimit(options)) {
					break;
				}
				std::string text = CleanNodeText(instance, options.preserve_whitespace);
				if (!text.empty()) {
					list_text_samples.push_back(text);
				}
			}
			if (!list_text_samples.empty()) {
				std::string list_text_winning_fmt;
				LogicalType text_type = InferTypeFromSamples(list_text_samples, options, list_text_winning_fmt);
				// Insert #text as first field (before attribute fields)
				struct_fields.insert(struct_fields.begin(),
				                     make_pair(CompatMakeIdentifier(options.text_key), text_type));
			}
		}

		// 3. Add child elements as STRUCT fields (if any)
		if (!children.names.empty()) {
			for (idx_t g = 0; g < children.names.size(); g++) {
				const std::string &child_name = children.names[g];
				ColumnAnalysis nested_col(child_name, false);
				if (!options.force_list.empty()) {
					nested_col.ancestors = column.ancestors;
					nested_col.ancestors.push_back(column.name);
				}
				nested_col.instances = std::move(children.nodes[g]);
				nested_col.occurrence_count = children.max_counts[g];
				nested_col.repeats_in_record = children.max_counts[g] > 1;

				// Recursively infer type with decreased depth.
				// nested_winning_fmt is still discarded: no per-field format map is threaded
				// through the type tree. Extraction no longer depends on one -- a nested temporal
				// value that default parsing rejects is retried against the same candidate list
				// this inference used (TryParseTemporalWithCandidates, issue #159).
				std::string nested_winning_fmt;
				LogicalType child_type = InferColumnType(nested_col, remaining_depth - 1, options, nested_winning_fmt);
				struct_fields.push_back(make_pair(CompatMakeIdentifier(child_name), child_type));
			}
		}

		if (!children.names.empty()) {
			add_mixed_text_field(children.names, struct_fields);
		}

		if (!struct_fields.empty()) {
			return LogicalType::LIST(LogicalType::STRUCT(struct_fields));
		}

		// Fallback: LIST<opaque type>
		return LogicalType::LIST(XMLTypes::OpaqueType(options.opaque_type_name));
	}

	// Single complex element per record → could be STRUCT
	auto children = GroupChildElements(column.instances, options);

	if (!children.names.empty()) {
		// Build STRUCT type from children IN DOCUMENT ORDER
		child_list_t<LogicalType> struct_fields;

		// Attributes come first as VARCHAR fields, as in the repeated-element branch
		for (const auto &attr_name : CollectAttributeNames(column.instances, options, children.names)) {
			struct_fields.push_back(make_pair(CompatMakeIdentifier(attr_name), LogicalType::VARCHAR));
		}

		for (idx_t g = 0; g < children.names.size(); g++) {
			const std::string &child_name = children.names[g];
			ColumnAnalysis nested_col(child_name, false);
			if (!options.force_list.empty()) {
				nested_col.ancestors = column.ancestors;
				nested_col.ancestors.push_back(column.name);
			}
			nested_col.instances = std::move(children.nodes[g]);
			nested_col.occurrence_count = children.max_counts[g];
			nested_col.repeats_in_record = children.max_counts[g] > 1;

			// Recursively infer type with decreased depth.
			// nested_winning_fmt2 is discarded, as above; extraction falls back to the shared
			// candidate list rather than depending on it (issue #159).
			std::string nested_winning_fmt2;
			LogicalType child_type = InferColumnType(nested_col, remaining_depth - 1, options, nested_winning_fmt2);
			struct_fields.push_back(make_pair(CompatMakeIdentifier(child_name), child_type));
		}

		add_mixed_text_field(children.names, struct_fields);

		if (!struct_fields.empty()) {
			return LogicalType::STRUCT(struct_fields);
		}
	}

	// Check for text content with attributes (discovered across records)
	// This handles elements like <phone type="mobile">555-1234</phone> where
	// some instances have attributes and some don't
	if (options.attr_mode != "discard") {
		// Collect all unique attributes and text samples across ALL instances
		std::unordered_set<std::string> all_attrs;
		bool has_any_attrs = false;
		std::vector<std::string> cross_record_text_samples;

		for (xmlNodePtr instance : column.instances) {
			// Check for attributes
			for (xmlAttrPtr attr = instance->properties; attr; attr = attr->next) {
				if (attr->name) {
					std::string attr_name((const char *)attr->name);
					if (options.namespaces == "strip") {
						attr_name = StripNamespacePrefix(attr_name);
					}
					all_attrs.insert(attr_name);
					has_any_attrs = true;
				}
			}
			// Collect text content samples for type inference
			if (cross_record_text_samples.size() < XmlSampleLimit(options)) {
				std::string text = CleanNodeText(instance, options.preserve_whitespace);
				if (!text.empty()) {
					cross_record_text_samples.push_back(text);
				}
			}
		}

		// If we have attributes discovered across records, build STRUCT with text (when any) + attrs.
		// An attribute-only element such as <geo lat=".." lon=".."/> gets a STRUCT of its attributes.
		if (has_any_attrs) {
			child_list_t<LogicalType> struct_fields;

			// Add text content field with inferred type
			if (!cross_record_text_samples.empty()) {
				std::string text_winning_fmt;
				LogicalType text_type = InferTypeFromSamples(cross_record_text_samples, options, text_winning_fmt);
				struct_fields.push_back(make_pair(CompatMakeIdentifier(options.text_key), text_type));
			}

			// Add attribute fields (sorted for determinism)
			std::vector<std::string> sorted_attrs(all_attrs.begin(), all_attrs.end());
			std::sort(sorted_attrs.begin(), sorted_attrs.end());
			for (const auto &attr_name : sorted_attrs) {
				struct_fields.push_back(make_pair(CompatMakeIdentifier(attr_name), LogicalType::VARCHAR));
			}

			return LogicalType::STRUCT(struct_fields);
		}
	}

	// Fallback: opaque type
	return XMLTypes::OpaqueType(options.opaque_type_name);
}

// =============================================================================
// Streamed inference (inference_mode := 'sax'). XMLShapeAccumulator keeps, per element name and place,
// what InferColumnType reads from all instances, and InferSummaryType makes the same decisions from it.
// Each branch below mirrors the branch of InferColumnType it names.
// =============================================================================

// CollectAttributeNames over the names a summary kept. Those are first-seen and distinct, and the renaming
// below depends only on the name, so a later repeat of a name could not change the result.
std::vector<std::string> XMLSchemaInference::SummaryAttributeNames(const XMLShapeSummary &summary,
                                                                   const XMLSchemaOptions &options,
                                                                   const std::vector<std::string> &child_names) {
	std::vector<std::string> names;
	if (options.attr_mode == "discard") {
		return names;
	}
	const case_insensitive_set_t children(child_names.begin(), child_names.end());
	case_insensitive_set_t seen(child_names.begin(), child_names.end());
	for (auto attr_name : summary.attribute_names) {
		if (!options.attr_prefix.empty() && children.count(attr_name)) {
			attr_name = options.attr_prefix + attr_name;
		}
		if (seen.insert(attr_name).second) {
			names.push_back(attr_name);
		}
	}
	return names;
}

LogicalType XMLSchemaInference::InferSummaryType(const XMLShapeSummary &summary,
                                                 const std::vector<std::string> &ancestors, int remaining_depth,
                                                 const XMLSchemaOptions &options,
                                                 std::string &winning_datetime_format) {
	winning_datetime_format.clear();
	if (summary.is_attribute) {
		return LogicalType::VARCHAR;
	}
	bool force_as_list = !options.force_list.empty() && MatchesForceList(options.force_list, ancestors, summary.name);
	const bool keep_attributes = options.attr_mode != "discard";

	// Leaf: no instance has a child element, and none has an attribute that counts
	bool all_leaf = !summary.any_element_children && !(keep_attributes && summary.any_attributes);
	if (all_leaf) {
		std::vector<std::string> sample_values;
		for (idx_t i = 0; i < summary.text_samples.size(); i++) {
			if (!(keep_attributes && summary.text_sample_has_attributes[i])) {
				sample_values.push_back(summary.text_samples[i]);
			}
		}
		bool no_evidence = summary.text_samples.empty() && options.empty_elements != "string";
		LogicalType scalar_type =
		    no_evidence ? LogicalType::SQLNULL : InferTypeFromSamples(sample_values, options, winning_datetime_format);
		if (force_as_list || summary.repeats) {
			return LogicalType::LIST(scalar_type);
		}
		return scalar_type;
	}

	// Mixed content: a leading text_key field
	auto add_mixed_text_field = [&](const std::vector<std::string> &child_names, child_list_t<LogicalType> &fields) {
		if (!summary.any_direct_text) {
			return;
		}
		for (const auto &name : child_names) {
			if (StringUtil::CIEquals(name, options.text_key)) {
				return;
			}
		}
		std::string text_winning_fmt;
		LogicalType text_type = summary.direct_text_samples.empty()
		                            ? LogicalType::VARCHAR
		                            : InferTypeFromSamples(summary.direct_text_samples, options, text_winning_fmt);
		fields.insert(fields.begin(), make_pair(CompatMakeIdentifier(options.text_key), text_type));
	};

	// Complex element at the depth limit
	if (remaining_depth <= 0) {
		if (force_as_list) {
			return LogicalType::LIST(XMLTypes::OpaqueType(options.opaque_type_name));
		}
		return XMLTypes::OpaqueType(options.opaque_type_name);
	}

	std::vector<std::string> child_names;
	for (auto &child : summary.children) {
		child_names.push_back(child->name);
	}
	std::vector<std::string> child_ancestors;
	if (!options.force_list.empty()) {
		child_ancestors = ancestors;
		child_ancestors.push_back(summary.name);
	}
	auto child_fields = [&](child_list_t<LogicalType> &fields) {
		for (auto &child : summary.children) {
			std::string nested_winning_fmt;
			LogicalType child_type =
			    InferSummaryType(*child, child_ancestors, remaining_depth - 1, options, nested_winning_fmt);
			fields.push_back(make_pair(CompatMakeIdentifier(child->name), child_type));
		}
	};

	// Repeats in a record, or forced to a list
	if (summary.repeats || force_as_list) {
		child_list_t<LogicalType> struct_fields;
		for (const auto &attr_name : SummaryAttributeNames(summary, options, child_names)) {
			struct_fields.push_back(make_pair(CompatMakeIdentifier(attr_name), LogicalType::VARCHAR));
		}
		if (child_names.empty() && !struct_fields.empty() && !summary.nonempty_samples.empty()) {
			std::string list_text_winning_fmt;
			LogicalType text_type = InferTypeFromSamples(summary.nonempty_samples, options, list_text_winning_fmt);
			struct_fields.insert(struct_fields.begin(), make_pair(CompatMakeIdentifier(options.text_key), text_type));
		}
		if (!child_names.empty()) {
			child_fields(struct_fields);
			add_mixed_text_field(child_names, struct_fields);
		}
		if (!struct_fields.empty()) {
			return LogicalType::LIST(LogicalType::STRUCT(struct_fields));
		}
		return LogicalType::LIST(XMLTypes::OpaqueType(options.opaque_type_name));
	}

	// Single complex element per record
	if (!child_names.empty()) {
		child_list_t<LogicalType> struct_fields;
		for (const auto &attr_name : SummaryAttributeNames(summary, options, child_names)) {
			struct_fields.push_back(make_pair(CompatMakeIdentifier(attr_name), LogicalType::VARCHAR));
		}
		child_fields(struct_fields);
		add_mixed_text_field(child_names, struct_fields);
		if (!struct_fields.empty()) {
			return LogicalType::STRUCT(struct_fields);
		}
	}

	// Text with attributes discovered across records
	if (keep_attributes && !summary.attribute_names.empty()) {
		child_list_t<LogicalType> struct_fields;
		if (!summary.nonempty_samples.empty()) {
			std::string text_winning_fmt;
			LogicalType text_type = InferTypeFromSamples(summary.nonempty_samples, options, text_winning_fmt);
			struct_fields.push_back(make_pair(CompatMakeIdentifier(options.text_key), text_type));
		}
		std::vector<std::string> sorted_attrs(summary.attribute_names.begin(), summary.attribute_names.end());
		std::sort(sorted_attrs.begin(), sorted_attrs.end());
		for (const auto &attr_name : sorted_attrs) {
			struct_fields.push_back(make_pair(CompatMakeIdentifier(attr_name), LogicalType::VARCHAR));
		}
		return LogicalType::STRUCT(struct_fields);
	}

	return XMLTypes::OpaqueType(options.opaque_type_name);
}

XMLShapeAccumulator::XMLShapeAccumulator(const XMLSchemaOptions &options_p) : options(options_p) {
	int effective_depth = options.max_depth;
	if (effective_depth > 20 || effective_depth < 0) {
		effective_depth = 20;
	}
	remaining_depth = effective_depth - 2;
}

// One instance of an element: its flags, attribute names, text samples and, while depth allows, its children
void XMLShapeAccumulator::AddInstance(XMLShapeSummary &summary, xmlNodePtr node, int depth_left) {
	const idx_t limit = XmlSampleLimit(options);
	const idx_t instance = summary.instances_seen++;
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			summary.any_element_children = true;
			break;
		}
	}
	summary.any_attributes = summary.any_attributes || node->properties != nullptr;
	if (options.attr_mode != "discard") {
		for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
			if (!attr->name) {
				continue;
			}
			std::string attr_name((const char *)attr->name);
			if (options.namespaces == "strip") {
				attr_name = XMLSchemaInference::StripNamespacePrefix(attr_name);
			}
			if (summary.attribute_seen.insert(attr_name).second) {
				summary.attribute_names.push_back(attr_name);
			}
		}
	}
	const bool direct_text = HasDirectText(node);
	summary.any_direct_text = summary.any_direct_text || direct_text;
	if (summary.text_samples.size() < limit || summary.nonempty_samples.size() < limit ||
	    (direct_text && summary.direct_text_samples.size() < limit)) {
		std::string text = XMLSchemaInference::CleanNodeText(node, options.preserve_whitespace);
		if (!text.empty()) {
			const bool is_null = IsNullString(text, options);
			if (summary.nonempty_samples.size() < limit) {
				summary.nonempty_samples.push_back(text);
			}
			if (!is_null && direct_text && summary.direct_text_samples.size() < limit) {
				summary.direct_text_samples.push_back(text);
			}
			if (!is_null && summary.text_samples.size() < limit) {
				summary.text_samples.push_back(std::move(text));
				summary.text_sample_has_attributes.push_back(node->properties != nullptr);
			}
		}
	}
	if (depth_left <= 0) {
		return;
	}
	// GroupChildElements: names without case, the prefix cut under namespaces 'strip'
	const bool strip = options.namespaces == "strip";
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type != XML_ELEMENT_NODE) {
			continue;
		}
		const char *name = (const char *)child->name;
		if (strip) {
			const char *colon = strchr(name, ':');
			if (colon) {
				name = colon + 1;
			}
		}
		std::string key(name);
		auto entry = summary.child_index.find(key);
		idx_t group;
		if (entry == summary.child_index.end()) {
			group = summary.children.size();
			summary.child_index.emplace(key, group);
			summary.children.push_back(make_uniq<XMLShapeSummary>(key, false));
			summary.child_last_parent.push_back(instance);
			summary.child_count_in_parent.push_back(0);
		} else {
			group = entry->second;
		}
		if (summary.child_last_parent[group] != instance) {
			summary.child_last_parent[group] = instance;
			summary.child_count_in_parent[group] = 0;
		}
		auto &child_summary = *summary.children[group];
		int count = ++summary.child_count_in_parent[group];
		child_summary.occurrence_count = MaxValue<idx_t>(child_summary.occurrence_count, idx_t(count));
		child_summary.repeats = child_summary.occurrence_count > 1;
		AddInstance(child_summary, child, depth_left - 1);
	}
}

idx_t XMLShapeAccumulator::TopLevelColumn(const std::string &name, bool is_attribute) {
	std::string key = is_attribute ? "\x01" + name : name;
	auto it = column_index.find(key);
	if (it == column_index.end()) {
		it = column_index.emplace(key, columns.size()).first;
		columns.push_back(make_uniq<XMLShapeSummary>(name, is_attribute));
		last_record.push_back(DConstants::INVALID_INDEX);
		count_in_record.push_back(0);
	}
	return it->second;
}

// IdentifyColumns for one record
void XMLShapeAccumulator::AddRecord(xmlNodePtr record) {
	const idx_t record_idx = record_count++;
	if (record_idx == 0) {
		first_record_name = (const char *)record->name;
		if (options.namespaces == "strip") {
			first_record_name = XMLSchemaInference::StripNamespacePrefix(first_record_name);
		}
		record_local_name = XMLSchemaInference::StripNamespacePrefix((const char *)record->name);
	}
	if (remaining_depth < 0) {
		return;
	}
	if (options.attr_mode != "discard") {
		for (xmlAttrPtr attr = record->properties; attr; attr = attr->next) {
			if (!attr->name) {
				continue;
			}
			std::string attr_name((const char *)attr->name);
			auto col_idx =
			    TopLevelColumn(options.attr_mode == "prefixed" ? options.attr_prefix + attr_name : attr_name, true);
			columns[col_idx]->occurrence_count++;
		}
	}
	for (xmlNodePtr child = record->children; child; child = child->next) {
		if (child->type != XML_ELEMENT_NODE) {
			continue;
		}
		std::string element_name((const char *)child->name);
		if (options.namespaces == "strip") {
			element_name = XMLSchemaInference::StripNamespacePrefix(element_name);
		}
		auto col_idx = TopLevelColumn(element_name, false);
		auto &col = *columns[col_idx];
		col.occurrence_count++;
		if (last_record[col_idx] != record_idx) {
			last_record[col_idx] = record_idx;
			count_in_record[col_idx] = 0;
		}
		if (++count_in_record[col_idx] > 1) {
			col.repeats = true;
		}
		AddInstance(col, child, remaining_depth);
	}
}

// InferSchemaFromDocument from the record identification on
std::vector<XMLColumnInfo> XMLShapeAccumulator::Finish() {
	std::vector<XMLColumnInfo> result;
	if (record_count == 0) {
		return result;
	}
	if (remaining_depth < 0) {
		result.emplace_back(first_record_name, XMLTypes::OpaqueType(options.opaque_type_name), false, "", 1.0);
		return result;
	}
	// IdentifyColumns: under attr_mode 'columns' an attribute named like a child element takes attr_prefix
	if (options.attr_mode == "columns" && !options.attr_prefix.empty()) {
		for (auto &col : columns) {
			if (col->is_attribute && column_index.count(col->name)) {
				col->name = options.attr_prefix + col->name;
			}
		}
	}
	std::vector<std::string> ancestors;
	if (!options.force_list.empty()) {
		ancestors.push_back(record_local_name);
	}
	constexpr int64_t max_exact = int64_t(1) << 53;
	for (auto &col : columns) {
		std::string winning_fmt;
		LogicalType col_type =
		    XMLSchemaInference::InferSummaryType(*col, ancestors, remaining_depth, options, winning_fmt);
		double confidence = static_cast<double>(col->occurrence_count) / record_count;
		XMLColumnInfo col_info(col->name, col_type, col->is_attribute, "", confidence);
		col_info.winning_datetime_format = winning_fmt;
		if (col_type.id() == LogicalTypeId::BIGINT) {
			// SampledIntegersFitDouble: its sample is the leaf sample
			bool fits = true;
			for (const auto &text : col->text_samples) {
				int64_t value;
				if (!TryCast::Operation(string_t(text), value, true) || value > max_exact || value < -max_exact) {
					fits = false;
					break;
				}
			}
			col_info.integers_fit_double = fits;
		}
		result.push_back(std::move(col_info));
	}
	if (result.empty()) {
		result.emplace_back("content", LogicalType::VARCHAR, false, "", 1.0);
	}
	return result;
}

std::vector<ElementPattern> XMLSchemaInference::AnalyzeDocumentStructure(const std::string &xml_content,
                                                                         const XMLSchemaOptions &options) {
	XMLDocRAII xml_doc(xml_content);
	if (!xml_doc.IsValid()) {
		return {};
	}

	std::unordered_map<std::string, ElementPattern> pattern_map;

	// Find the root element or use specified root
	xmlNodePtr root = xmlDocGetRootElement(xml_doc.doc);
	if (!root) {
		return {};
	}

	// Determine which elements to analyze as records
	std::vector<xmlNodePtr> record_elements;

	// If record_element is specified, use XPath to find those elements
	if (!options.record_element.empty()) {
		record_elements = FindRecordElements(xml_doc, options.record_element);
	}
	// If a specific root element is specified, find it
	else if (!options.root_element.empty()) {
		root = FindRootElement(root, options.root_element);

		// Collect immediate children of the specified root
		for (xmlNodePtr child = root->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				record_elements.push_back(child);
			}
		}
	}
	// Auto-detect: use deterministic hierarchy (root → rows → columns → nested)
	else {
		// Default behavior: immediate children of root are row-level elements
		// This creates a predictable schema where:
		// - Level 0 (root): Container, not data
		// - Level 1 (root's children): Each child becomes one row
		// - Level 2 (grandchildren): Become columns (scalar or arrays if repeating)
		// - Level 3+ (deeper): Become nested types (STRUCT, LIST)
		for (xmlNodePtr child = root->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				record_elements.push_back(child);
			}
		}
	}

	// Analyze the children of each record element (these become columns)
	// With deterministic hierarchy: record elements are rows, their children are columns
	// We need to:
	// 1. Extract attributes from the record element itself (if any)
	// 2. Analyze each child element recursively for nested structure

	// Track record-level attributes separately (they become columns too)
	std::unordered_map<std::string, int32_t> record_attributes;

	for (xmlNodePtr record_node : record_elements) {
		// Check for attributes on the record element itself
		for (xmlAttrPtr attr = record_node->properties; attr; attr = attr->next) {
			if (attr->name) {
				std::string attr_name((const char *)attr->name);
				record_attributes[attr_name]++;
			}
		}

		// Analyze each child element (these become columns)
		for (xmlNodePtr child = record_node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				// Each child will be recursively analyzed to understand nested structure,
				// but only direct children of the record elements will become top-level columns
				AnalyzeElement(child, pattern_map, options);
			}
		}
	}

	// Create a special pattern for record-level attributes if any exist
	if (!record_attributes.empty()) {
		std::string record_element_name =
		    record_elements.empty() ? "record" : std::string((const char *)record_elements[0]->name);
		auto &record_pattern = pattern_map[record_element_name];
		record_pattern.name = record_element_name;
		record_pattern.attribute_counts = record_attributes;
		record_pattern.occurrence_count = record_elements.size();
		record_pattern.has_attributes = true;
	}

	// Second pass: compute children_have_attributes and all_children_conforming
	for (auto &pattern_pair : pattern_map) {
		auto &pattern = pattern_pair.second;

		if (pattern.has_children) {
			pattern.children_have_attributes = false;
			pattern.all_children_conforming = true;

			// Check child attributes and consistency for proper tier detection
			XMLTier first_child_tier = XMLTier::FALLBACK_TO_XML; // Use as invalid sentinel
			bool children_have_consistent_tiers = true;
			bool first_child_set = false;

			for (const auto &child_name_count : pattern.child_element_counts) {
				const auto &child_name = child_name_count.first;
				auto child_iter = pattern_map.find(child_name);

				if (child_iter != pattern_map.end()) {
					const auto &child_pattern = child_iter->second;

					// Check if this child has attributes
					if (!child_pattern.attribute_counts.empty()) {
						pattern.children_have_attributes = true;
					}

					// Check consistency: for homogeneous lists, all children must have same tier
					XMLTier child_tier = child_pattern.GetTier();

					if (!first_child_set) {
						// First child - set the expected tier
						first_child_tier = child_tier;
						first_child_set = true;
					} else if (pattern.all_children_same_name && child_tier != first_child_tier) {
						// For LIST candidates, children must have identical tiers
						children_have_consistent_tiers = false;
					}
					// For STRUCT candidates, different tiers are OK as long as each is valid
				} else {
					// Child pattern not found - not conforming
					pattern.all_children_conforming = false;
					children_have_consistent_tiers = false;
				}
			}

			// Update conforming flag based on consistency check
			pattern.all_children_conforming = children_have_consistent_tiers;
		}
	}

	// Convert map to vector and sort by frequency
	std::vector<ElementPattern> patterns;
	for (const auto &pair : pattern_map) {
		patterns.push_back(pair.second);
	}

	std::sort(patterns.begin(), patterns.end(),
	          [](const ElementPattern &a, const ElementPattern &b) { return a.occurrence_count > b.occurrence_count; });

	return patterns;
}

void XMLSchemaInference::AnalyzeElement(xmlNodePtr node, std::unordered_map<std::string, ElementPattern> &patterns,
                                        const XMLSchemaOptions &options, int32_t current_depth) {
	if (!node || node->type != XML_ELEMENT_NODE) {
		return;
	}

	// Optional depth limiting for performance (unlimited by default)
	if (options.max_depth >= 0 && current_depth >= options.max_depth) {
		return;
	}

	std::string element_name((const char *)node->name);
	auto &pattern = patterns[element_name];
	pattern.name = element_name;
	pattern.occurrence_count++;

	// Check for text content
	std::string text_content = CleanNodeText(node, options.preserve_whitespace);
	if (!text_content.empty()) {
		pattern.has_text = true;
		if (pattern.sample_values.size() < XmlSampleLimit(options)) { // #102: was hardcoded 20
			pattern.sample_values.push_back(text_content);
		}
	}

	// Check for attributes
	for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
		if (attr->name) {
			std::string attr_name((const char *)attr->name);
			pattern.attribute_counts[attr_name]++;
		}
	}

	// Check for child elements and analyze nested structure
	bool has_element_children = false;
	std::unordered_map<std::string, int32_t> child_counts;
	std::vector<std::string> child_names_ordered;

	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			has_element_children = true;
			std::string child_name((const char *)child->name);

			// Track child element frequencies
			child_counts[child_name]++;
			pattern.child_element_counts[child_name]++;

			// Track order of first occurrence for STRUCT detection
			if (child_counts[child_name] == 1) {
				child_names_ordered.push_back(child_name);
			}

			// Recursively analyze children (but limit depth)
			AnalyzeElement(child, patterns, options, current_depth + 1);
		}
	}

	pattern.has_children = has_element_children;

	// Analyze nested structure patterns
	if (has_element_children) {
		// Check if this looks like an array container (repeated elements of same type)
		if (child_counts.size() == 1) {
			// Single type of child element repeated multiple times = this element contains a LIST
			auto child_name = child_counts.begin()->first;
			auto child_count = child_counts.begin()->second;
			if (child_count > 1) {
				// This element contains multiple instances of the same child = LIST container
				pattern.appears_in_array = true;
				pattern.has_homogeneous_structure = true;
			}
		} else if (child_counts.size() > 1) {
			// Multiple different child elements = potential STRUCT
			// Check if structure is consistent (all children appear only once)
			bool is_struct_like = true;
			for (const auto &child_pair : child_counts) {
				if (child_pair.second > 1) {
					is_struct_like = false;
					break;
				}
			}
			if (is_struct_like) {
				pattern.has_homogeneous_structure = true;
			}
		}

		// Store sample structure for consistency checking
		if (pattern.child_structures.size() < 5) { // Limit samples
			std::unordered_map<std::string, std::string> structure_sample;
			for (const auto &child_name : child_names_ordered) {
				structure_sample[child_name] = "element"; // Could enhance with type info
			}
			pattern.child_structures.push_back(structure_sample);
		}
	}

	// Compute flags for 6-tier priority system
	pattern.is_scalar = pattern.has_text && !pattern.has_children;
	pattern.has_attributes = !pattern.attribute_counts.empty();

	// Analyze child name patterns
	if (pattern.has_children) {
		pattern.all_children_same_name = (child_counts.size() == 1);

		// Check if all children have different names (no repeats)
		pattern.all_children_different_name = true;
		for (const auto &child_pair : child_counts) {
			if (child_pair.second > 1) {
				pattern.all_children_different_name = false;
				break;
			}
		}

		// We'll compute children_have_attributes and all_children_conforming
		// in a second pass after all patterns are analyzed
	}
}

// The wall-clock time a TIMETZ keeps beside its offset. TryToTime rejects any nonzero offset.
static dtime_t ParsedWallClockTime(const StrpTimeFormat::ParseResult &parse_result) {
	return Time::FromTime(parse_result.data[3], parse_result.data[4], parse_result.data[5], parse_result.GetMicros());
}

static bool TryMatchDatetimeFormat(const std::string &value, StrpTimeFormat &strp_format,
                                   const LogicalType &expected_type) {
	switch (expected_type.id()) {
	case LogicalTypeId::DATE: {
		date_t result;
		return strp_format.TryParseDate(value.c_str(), value.size(), result);
	}
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ: {
		timestamp_t result;
		return strp_format.TryParseTimestamp(value.c_str(), value.size(), result);
	}
	case LogicalTypeId::TIME: {
		StrpTimeFormat::ParseResult parse_result;
		if (!strp_format.Parse(value.c_str(), value.size(), parse_result)) {
			return false;
		}
		dtime_t time_result;
		return parse_result.TryToTime(time_result);
	}
	case LogicalTypeId::TIME_TZ: {
		StrpTimeFormat::ParseResult parse_result;
		return strp_format.Parse(value.c_str(), value.size(), parse_result);
	}
	default:
		return false;
	}
}

// DuckDB's VARCHAR to TIMESTAMPTZ and TIMETZ casts, as the query bound them. With ICU loaded they are ICU's casts,
// which resolve zone names and read zoneless text in the session TimeZone. Without ICU they are the core casts, which
// read zoneless text as UTC and reject zone names. Either way read_xml reads the instant ::TIMESTAMPTZ reads (#242).
struct XMLZoneCasts {
	explicit XMLZoneCasts(ClientContext &context)
	    : timestamp_tz(Bind(context, LogicalType::TIMESTAMP_TZ), LogicalType::TIMESTAMP_TZ),
	      time_tz(Bind(context, LogicalType::TIME_TZ), LogicalType::TIME_TZ) {
	}

	// Cast text to TIMESTAMPTZ or TIMETZ. False when the cast rejects it, for example for an unknown zone name.
	bool TryCast(const std::string &text, const LogicalType &target_type, Value &result) const {
		auto &entry = target_type.id() == LogicalTypeId::TIME_TZ ? time_tz : timestamp_tz;
		auto call = entry.Acquire();
		// The string_t points at text, which outlives the call. SetValue would copy each value into the pooled
		// vector's string heap, which then grows with every value read.
		CompatFlatData<string_t>(call->source)[0] = string_t(text.c_str(), UnsafeNumericCast<uint32_t>(text.size()));
		CompatFlatValidity(call->source).SetValid(0);
		CompatFlatValidity(call->target).SetValid(0);
		std::string error;
		const bool ok = CompatRunCast(entry.cast, call->source, call->target, 1, &error, call->local_state.get());
		if (ok && error.empty()) {
			result = call->target.GetValue(0);
		}
		entry.Release(std::move(call));
		return ok && error.empty() && !result.IsNull();
	}

private:
	// What one call needs: the cast's local state and a one-row vector each way.
	struct CallState {
		CallState(const BoundCastInfo &cast, const LogicalType &target_type)
		    : local_state(CompatInitCastLocalState(cast)), source(LogicalType::VARCHAR, 1), target(target_type, 1) {
		}
		unique_ptr<FunctionLocalState> local_state;
		Vector source;
		Vector target;
	};

	// One bound cast, and the call states its calls have finished with. A call takes a free one when there is
	// one: making ICU's calendar and the two vectors for every value doubled the time to read a column.
	struct Entry {
		Entry(BoundCastInfo cast_p, const LogicalType &target_type_p)
		    : cast(std::move(cast_p)), target_type(target_type_p) {
		}
		unique_ptr<CallState> Acquire() const {
			{
				lock_guard<mutex> guard(lock);
				if (!free_calls.empty()) {
					auto call = std::move(free_calls.back());
					free_calls.pop_back();
					return call;
				}
			}
			return make_uniq<CallState>(cast, target_type);
		}
		void Release(unique_ptr<CallState> call) const {
			lock_guard<mutex> guard(lock);
			free_calls.push_back(std::move(call));
		}

		BoundCastInfo cast;
		LogicalType target_type;
		mutable mutex lock;
		mutable vector<unique_ptr<CallState>> free_calls;
	};

	static BoundCastInfo Bind(ClientContext &context, const LogicalType &target_type) {
		GetCastFunctionInput input(context);
		return DBConfig::GetConfig(context).GetCastFunctions().GetCastFunction(LogicalType::VARCHAR, target_type,
		                                                                       input);
	}

	Entry timestamp_tz;
	Entry time_tz;
};

std::shared_ptr<const XMLZoneCasts> XMLSchemaInference::BindZoneCasts(ClientContext &context) {
	return std::make_shared<const XMLZoneCasts>(context);
}

static void ThrowUnresolvedZoneName(const std::string &text, const std::string &zone) {
	throw ConversionException("Could not read '%s' as TIMESTAMPTZ: the time zone name '%s' is not known. Zone names "
	                          "resolve when the ICU extension is loaded, to the zones ICU knows. Otherwise use a "
	                          "numeric offset",
	                          text, zone);
}

// A wall-clock timestamp with no numeric offset, and the zone name its text gave (or empty), read as ::TIMESTAMPTZ
// reads it. Without zone casts, zoneless text reads as UTC. False for a zone name that does not resolve.
static bool TryReadWallClockTimestampTZ(timestamp_t wall_clock, const std::string &zone,
                                        const XMLSchemaOptions &options, Value &result) {
	if (options.zone_casts) {
		auto text = Timestamp::ToString(wall_clock);
		if (!zone.empty()) {
			text += " " + zone;
		}
		return options.zone_casts->TryCast(text, LogicalType::TIMESTAMP_TZ, result);
	}
	if (!zone.empty() && !StringUtil::CIEquals(zone, "UTC")) {
		return false;
	}
	result = Value::TIMESTAMPTZ(timestamp_tz_t(wall_clock));
	return true;
}

// A strptime result as TIMESTAMPTZ. A %z offset fixes the instant. Otherwise the wall-clock time reads in the %Z
// zone, or in the session TimeZone, as ::TIMESTAMPTZ reads it (issue #242). Core strptime discards a %Z name.
static bool TryParseResultToTimestampTZ(const StrpTimeFormat &format, StrpTimeFormat::ParseResult &parse_result,
                                        const XMLSchemaOptions &options, Value &result) {
	timestamp_t parsed;
	if (!parse_result.TryToTimestamp(parsed)) {
		return false;
	}
	if (format.HasFormatSpecifier(StrTimeSpecifier::UTC_OFFSET)) {
		result = Value::TIMESTAMPTZ(timestamp_tz_t(parsed));
		return true;
	}
	return TryReadWallClockTimestampTZ(parsed, parse_result.tz, options, result);
}

// A strptime result as TIMETZ. A %z offset is kept. ::TIMETZ takes no zone name, so a %Z name other than UTC is
// rejected, not dropped. Otherwise the time takes the session zone's offset, as ::TIMETZ gives it (issue #242).
static bool TryParseResultToTimeTZ(const StrpTimeFormat &format, StrpTimeFormat::ParseResult &parse_result,
                                   const XMLSchemaOptions &options, Value &result) {
	const auto wall_clock = ParsedWallClockTime(parse_result);
	if (format.HasFormatSpecifier(StrTimeSpecifier::UTC_OFFSET)) {
		result = Value::TIMETZ(dtime_tz_t(wall_clock, parse_result.data[7]));
		return true;
	}
	if (!parse_result.tz.empty() && !StringUtil::CIEquals(parse_result.tz, "UTC")) {
		return false;
	}
	if (parse_result.tz.empty() && options.zone_casts) {
		return options.zone_casts->TryCast(Time::ToString(wall_clock), LogicalType::TIME_TZ, result);
	}
	result = Value::TIMETZ(dtime_tz_t(wall_clock, 0));
	return true;
}

// Text DuckDB's timestamp parser reads, with no numeric offset, read as ::TIMESTAMPTZ reads it (issue #242). False
// for a numeric offset, which Timestamp::FromString(text, true) applies the same way, and for text the parser rejects.
static bool TryReadTimestampTZWithoutOffset(const std::string &text, const XMLSchemaOptions &options, Value &result) {
	if (!options.zone_casts) {
		return false;
	}
	timestamp_t parsed;
	bool has_offset = false;
	string_t tz(nullptr, 0);
	if (Timestamp::TryConvertTimestampTZ(text.c_str(), text.size(), parsed, true, has_offset, tz) !=
	        TimestampCastResult::SUCCESS ||
	    has_offset) {
		return false;
	}
	return options.zone_casts->TryCast(text, LogicalType::TIMESTAMP_TZ, result);
}

// The datetime formats scanned when the user supplied none. Defined once, at file scope,
// because BOTH inference and extraction must consult the same list: the whole defect behind
// issue #159 was the two disagreeing about what a temporal value looks like.
static const std::vector<std::string> &EffectiveDatetimeCandidates(const XMLSchemaOptions &options) {
	static const std::vector<std::string> auto_candidates = {
	    "%Y-%m-%dT%H:%M:%S.%f%z",
	    "%Y-%m-%dT%H:%M:%S%z",
	    "%Y-%m-%dT%H:%M:%S.%f",
	    "%Y-%m-%dT%H:%M:%S",
	    "%Y-%m-%d %H:%M:%S.%f%z",
	    "%Y-%m-%d %H:%M:%S%z",
	    "%Y-%m-%d %H:%M:%S.%f",
	    "%Y-%m-%d %H:%M:%S",
	    "%Y-%m-%d",
	    "%m/%d/%Y",
	    "%d/%m/%Y",
	    "%Y/%m/%d",
	    "%H:%M:%S",
	    "%I:%M:%S %p",
	    "%H:%M",
	};
	static const std::vector<std::string> none;
	if (!options.datetime_format_candidates.empty()) {
		return options.datetime_format_candidates;
	}
	return options.temporal_detection ? auto_candidates : none;
}

// Parse text into a temporal target using the candidate list inference used, returning false
// when no candidate matches, and -- importantly -- also when two candidates disagree about what
// the value means.
//
// The disagreement rule is what keeps this honest. Inference eliminates candidates using EVERY
// sample in a column, so a single unambiguous "25/12/2024" settles that column on %d/%m/%Y for
// good. This function sees one value and cannot repeat that elimination, while the auto list holds
// both %m/%d/%Y and %d/%m/%Y. Taking the first candidate that parses would read "01/02/2024" as
// 2 January, while the very same extension reads the very same data as 1 February at top level,
// where the column's winning format IS threaded through. A silently transposed date is worse than
// the NULL this fix set out to remove, so when candidates disagree we decline and let the original
// conversion error stand. An explicit datetime_format resolves to a single format ('us' is exactly
// {%m/%d/%Y}), so the rule cannot fire for a user who declared one.
//
// A value arrives here with no format whenever none was ever recorded: InferColumnType computes a
// nested field's winning format and discards it, and LIST elements never carried one. Only
// consulted after default parsing has failed, so a value that already parsed keeps its meaning.
// When two candidates disagree, ambiguous_formats (if given) receives them, so the caller's error can
// name the formats instead of the ISO form neither one is (issue #247).
static bool TryParseTemporalWithCandidates(const std::string &text, const LogicalType &target_type,
                                           const XMLSchemaOptions &options, Value &result,
                                           std::string *ambiguous_formats = nullptr) {
	bool found = false;
	Value agreed;
	std::string agreed_format;
	for (const auto &format : EffectiveDatetimeCandidates(options)) {
		StrpTimeFormat strp_format;
		if (!StrTimeFormat::ParseFormatSpecifier(format, strp_format).empty()) {
			continue; // not a usable format string
		}
		Value parsed;
		switch (target_type.id()) {
		case LogicalTypeId::DATE: {
			date_t date_result;
			if (!strp_format.TryParseDate(text.c_str(), text.size(), date_result)) {
				continue;
			}
			parsed = Value::DATE(date_result);
			break;
		}
		case LogicalTypeId::TIMESTAMP: {
			timestamp_t ts_result;
			if (!strp_format.TryParseTimestamp(text.c_str(), text.size(), ts_result)) {
				continue;
			}
			parsed = Value::TIMESTAMP(ts_result);
			break;
		}
		case LogicalTypeId::TIMESTAMP_TZ: {
			StrpTimeFormat::ParseResult parse_result;
			if (!strp_format.Parse(text.c_str(), text.size(), parse_result) ||
			    !TryParseResultToTimestampTZ(strp_format, parse_result, options, parsed)) {
				continue;
			}
			break;
		}
		case LogicalTypeId::TIME: {
			StrpTimeFormat::ParseResult parse_result;
			dtime_t time_result;
			if (!strp_format.Parse(text.c_str(), text.size(), parse_result) || !parse_result.TryToTime(time_result)) {
				continue;
			}
			parsed = Value::TIME(time_result);
			break;
		}
		case LogicalTypeId::TIME_TZ: {
			StrpTimeFormat::ParseResult parse_result;
			if (!strp_format.Parse(text.c_str(), text.size(), parse_result) ||
			    !TryParseResultToTimeTZ(strp_format, parse_result, options, parsed)) {
				continue;
			}
			break;
		}
		default:
			return false;
		}

		if (!found) {
			agreed = parsed;
			agreed_format = format;
			found = true;
		} else if (!(agreed == parsed)) {
			// Two candidates read the same text as different instants. Inference could settle this
			// by eliminating across the whole column; from a single value we cannot. Decline rather
			// than guess, so the caller surfaces its conversion error instead of a wrong date.
			if (ambiguous_formats) {
				*ambiguous_formats = "'" + agreed_format + "' and '" + format + "'";
			}
			return false;
		}
	}
	if (found) {
		result = agreed;
	}
	return found;
}

// The value fits two candidate formats that read it differently, and no format was recorded for its
// column: files in a union inferred different day/month orders, or the column is nested.
static void ThrowIfAmbiguousTemporal(const std::string &text, const LogicalType &target_type,
                                     const std::string &ambiguous_formats) {
	if (ambiguous_formats.empty()) {
		return;
	}
	throw ConversionException("Could not read '%s' as %s: it fits both %s, which read it differently. Supply "
	                          "datetime_format to choose one",
	                          text, target_type.ToString(), ambiguous_formats);
}

// Split a trailing UTC designator ('Z', or 'UTC' with optional leading whitespace) off a time value.
// Both name a zero offset, so the bare time is the same instant.
static bool StripUtcDesignator(const std::string &text, std::string &bare) {
	idx_t end = text.size();
	while (end > 0 && StringUtil::CharacterIsSpace(text[end - 1])) {
		end--;
	}
	idx_t suffix = end;
	if (end >= 1 && (text[end - 1] == 'Z' || text[end - 1] == 'z')) {
		suffix = end - 1;
	} else if (end >= 3 && StringUtil::CIEquals(text.substr(end - 3, 3), "UTC")) {
		suffix = end - 3;
	} else {
		return false;
	}
	bare = text.substr(0, suffix);
	return true;
}

static ConversionException TimeOffsetException(const std::string &text) {
	return ConversionException("Could not read '%s' as TIME without dropping its UTC offset. Use TIMETZ to keep it",
	                           text);
}

// Read text as a time of day with DuckDB's strict casts, without dropping anything. The lenient cast
// ignores trailing text, reading '01:30:00 PM' as 01:30:00 and '13:30:00+05:00' as 13:30:00. A zero
// offset is lossless and reads as the bare time. A non-zero one throws rather than being dropped.
// A full timestamp reads as its time of day, as the lenient cast did. Returns false for text none of
// these accept, such as a 12-hour time, which the caller leaves to the datetime candidates.
static bool TryParseTimeOfDay(const std::string &text, dtime_t &result) {
	if (TryCast::Operation(string_t(text), result, true)) {
		return true;
	}
	std::string bare;
	if (StripUtcDesignator(text, bare) && TryCast::Operation(string_t(bare), result, true)) {
		return true;
	}
	dtime_tz_t with_offset;
	if (TryCast::Operation(string_t(text), with_offset, true)) {
		if (with_offset.offset() != 0) {
			throw TimeOffsetException(text);
		}
		result = with_offset.time();
		return true;
	}
	// The timestamp parser reads a trailing AM/PM as a time zone name and rejects it.
	timestamp_t local;
	timestamp_t utc;
	if (Timestamp::TryConvertTimestamp(text.c_str(), text.size(), local, false) != TimestampCastResult::SUCCESS ||
	    !CompatIsFinite(local)) {
		return false;
	}
	if (Timestamp::TryConvertTimestamp(text.c_str(), text.size(), utc, true) != TimestampCastResult::SUCCESS ||
	    utc != local) {
		throw TimeOffsetException(text);
	}
	result = Timestamp::GetTime(local);
	return true;
}

// Reject a timestamp whose trailing text is a timezone NAME that DuckDB cannot resolve.
//
// The two DuckDB lines disagree here. v1.5 returns ERROR_NON_UTC_TIMEZONE unconditionally once a
// non-UTC name is present. v2.0 returns SUCCESS for the same input when use_offset is false and
// silently discards the name -- so '2024-01-15 01:30:00 PM', whose trailing 'PM' BOTH lines parse
// as a timezone name rather than a meridiem marker, reads as 2024-01-15 01:30:00 on v2.0 instead
// of erroring. That is the same silent truncation #158 fixed for TIME, arriving through the
// TIMESTAMP path. Checking it here rather than trusting the cast makes both lines agree, and makes
// them agree on the SAFE answer.
//
// A numeric OFFSET is deliberately NOT this case: '...+05:00' parses with tz empty and has_offset
// set, and is accepted-and-ignored for TIMESTAMP on both lines. Narrowing that would change
// behaviour well beyond the defect, so this inspects the name only. UTC is allowed because it names
// a zero offset, so the bare timestamp is the same instant.
//
// For TIMESTAMPTZ this runs only after the zone casts rejected the name, or when there are none (issue #242).
static void RejectUnresolvedTimezoneName(const std::string &text, const LogicalType &target_type) {
	timestamp_t parsed;
	bool has_offset = false;
	string_t tz(nullptr, 0);
	if (Timestamp::TryConvertTimestampTZ(text.c_str(), text.size(), parsed, false, has_offset, tz) !=
	    TimestampCastResult::SUCCESS) {
		// Not parseable at all. Leave that error to the caller, which has a candidate-list fallback.
		return;
	}
	if (tz.GetSize() == 0) {
		return;
	}
	const auto tz_name = tz.GetString();
	if (StringUtil::CIEquals(tz_name, "UTC")) {
		return;
	}
	if (target_type.id() == LogicalTypeId::TIMESTAMP_TZ) {
		ThrowUnresolvedZoneName(text, tz_name);
	}
	throw ConversionException("Could not read '%s' as a timestamp without discarding its '%s' suffix, which is not a "
	                          "resolvable time zone. Supply datetime_format if it is a meridiem marker",
	                          text, tz_name);
}

LogicalType XMLSchemaInference::InferTypeFromSamples(const std::vector<std::string> &samples,
                                                     const XMLSchemaOptions &options,
                                                     std::string &winning_datetime_format) {
	winning_datetime_format.clear();

	if (options.all_varchar) {
		return LogicalType::VARCHAR;
	}
	if (samples.empty()) {
		return LogicalType::VARCHAR;
	}

	// Explicit candidates when the user gave them, else the built-in list when temporal_detection
	// is on, else empty. Shared with extraction so both scan the same formats (issue #159).
	const auto &effective_candidates = EffectiveDatetimeCandidates(options);

	// Per-column candidate elimination: pre-compile all formats once
	std::vector<bool> alive(effective_candidates.size(), true);
	std::vector<LogicalType> candidate_types;
	std::vector<StrpTimeFormat> compiled_formats(effective_candidates.size());
	for (size_t i = 0; i < effective_candidates.size(); i++) {
		candidate_types.push_back(ClassifyDatetimeFormat(effective_candidates[i]));
		StrTimeFormat::ParseFormatSpecifier(effective_candidates[i], compiled_formats[i]);
	}

	// The type each format yields under auto_type_candidates. Like an integer, a date widens to
	// TIMESTAMP when DATE is excluded, as read_csv's sniffer does. A format with no allowed type
	// starts eliminated.
	std::vector<LogicalType> result_types;
	for (size_t i = 0; i < effective_candidates.size(); i++) {
		result_types.push_back(AllowedTemporalType(options, candidate_types[i]));
		alive[i] = result_types[i].id() != LogicalTypeId::INVALID;
	}
	bool any_alive = std::find(alive.begin(), alive.end(), true) != alive.end();
	for (const auto &sample : samples) {
		if (sample.empty()) {
			continue; // Nulls/empty skip elimination
		}
		for (size_t i = 0; i < effective_candidates.size(); i++) {
			if (!alive[i])
				continue;
			if (!TryMatchDatetimeFormat(sample, compiled_formats[i], candidate_types[i])) {
				alive[i] = false;
			}
		}
		any_alive = false;
		for (bool a : alive) {
			if (a) {
				any_alive = true;
				break;
			}
		}
		if (!any_alive)
			break;
	}

	// First surviving candidate wins (priority = list order)
	if (any_alive) {
		for (size_t i = 0; i < effective_candidates.size(); i++) {
			if (alive[i]) {
				winning_datetime_format = effective_candidates[i];
				return result_types[i];
			}
		}
	}

	// No one format reads every sample, but each is a date or timestamp: the column is TIMESTAMP, as in
	// read_csv. It keeps no format, and the default cast reads ISO forms. A date-only sample keeps it
	// VARCHAR while DATE is a candidate, as in read_csv.
	auto is_date_only = [&](const std::string &sample) {
		for (size_t i = 0; i < effective_candidates.size(); i++) {
			if (candidate_types[i].id() == LogicalTypeId::DATE &&
			    TryMatchDatetimeFormat(sample, compiled_formats[i], candidate_types[i])) {
				return true;
			}
		}
		return false;
	};
	auto is_date_or_timestamp = [&](const std::string &sample_p) {
		// read_csv reads a trailing UTC name as a TIMESTAMP, since it names a zero offset (issue #242).
		auto sample = sample_p;
		auto end = sample.size();
		while (end > 0 && StringUtil::CharacterIsSpace(sample[end - 1])) {
			end--;
		}
		if (end > 3 && StringUtil::CIEquals(sample.substr(end - 3, 3), "UTC") &&
		    StringUtil::CharacterIsSpace(sample[end - 4])) {
			end -= 3;
			while (end > 0 && StringUtil::CharacterIsSpace(sample[end - 1])) {
				end--;
			}
			sample = sample.substr(0, end);
		}
		timestamp_t ts;
		if (!TryCast::Operation(string_t(sample), ts, true)) {
			return false;
		}
		for (size_t i = 0; i < effective_candidates.size(); i++) {
			auto id = candidate_types[i].id();
			if ((id == LogicalTypeId::DATE || id == LogicalTypeId::TIMESTAMP) &&
			    TryMatchDatetimeFormat(sample, compiled_formats[i], candidate_types[i])) {
				return true;
			}
		}
		return false;
	};
	if (!effective_candidates.empty() && IsAutoTypeCandidate(options, LogicalTypeId::TIMESTAMP)) {
		bool date_allowed = IsAutoTypeCandidate(options, LogicalTypeId::DATE);
		bool any_sample = false;
		bool all_match = true;
		for (const auto &sample : samples) {
			if (sample.empty()) {
				continue;
			}
			any_sample = true;
			if (!is_date_or_timestamp(sample) || (date_allowed && is_date_only(sample))) {
				all_match = false;
				break;
			}
		}
		if (any_sample && all_match) {
			return LogicalType::TIMESTAMP;
		}
	}

	// No date or timestamp form reads every sample, but DuckDB's cast reads each one as TIMESTAMPTZ: text with an
	// offset or a zone name, and zoneless text beside it. The column is TIMESTAMPTZ, as in read_csv, and keeps no
	// format, so each value reads through the same cast (issue #242). A date-only sample keeps it VARCHAR while
	// DATE is a candidate, as above. An explicit datetime_format decides alone, so this does not apply to it. An
	// infinite timestamp ('inf') does not count, as read_csv keeps 'infinity' beside zoned text VARCHAR.
	if (!effective_candidates.empty() && !options.has_explicit_datetime_format && options.zone_casts &&
	    IsAutoTypeCandidate(options, LogicalTypeId::TIMESTAMP_TZ)) {
		bool date_allowed = IsAutoTypeCandidate(options, LogicalTypeId::DATE);
		bool any_sample = false;
		bool all_match = true;
		for (const auto &sample : samples) {
			if (sample.empty()) {
				continue;
			}
			any_sample = true;
			// The core parser rejects most text cheaply, before the cast.
			timestamp_t parsed;
			bool has_offset = false;
			string_t tz(nullptr, 0);
			Value zoned;
			if (Timestamp::TryConvertTimestampTZ(sample.c_str(), sample.size(), parsed, true, has_offset, tz) !=
			        TimestampCastResult::SUCCESS ||
			    !CompatIsFinite(parsed) || (date_allowed && is_date_only(sample)) ||
			    !options.zone_casts->TryCast(sample, LogicalType::TIMESTAMP_TZ, zoned)) {
				all_match = false;
				break;
			}
		}
		if (any_sample && all_match) {
			return LogicalType::TIMESTAMP_TZ;
		}
	}

	// Each sample takes the narrowest allowed type that reads it: an integer the candidates exclude
	// from INTEGER widens to BIGINT, then DOUBLE, as read_csv's sniffer does.
	// GetMostSpecificType widens INTEGER to BIGINT when samples mix.
	auto allowed = [&options](LogicalTypeId id) {
		return IsAutoTypeCandidate(options, id);
	};
	std::vector<LogicalType> detected_types;
	for (const auto &sample : samples) {
		if (sample.empty())
			continue;
		bool is_integer = options.numeric_detection && IsInteger(sample, options.exact_numeric);
		int32_t int32_result;
		if (is_integer && allowed(LogicalTypeId::INTEGER) && TryCast::Operation(string_t(sample), int32_result, true)) {
			detected_types.push_back(LogicalType::INTEGER);
		} else if (is_integer && allowed(LogicalTypeId::BIGINT)) {
			detected_types.push_back(LogicalType::BIGINT);
		} else if (options.numeric_detection && allowed(LogicalTypeId::DOUBLE) &&
		           IsDouble(sample, options.exact_numeric)) {
			detected_types.push_back(LogicalType::DOUBLE);
		} else if (!is_integer && options.boolean_detection && allowed(LogicalTypeId::BOOLEAN) && IsBoolean(sample)) {
			// `1` and `0` read as integers first, so excluding the integer types cannot turn an
			// integer column BOOLEAN. read_csv keeps them VARCHAR under ['BOOLEAN'] too.
			detected_types.push_back(LogicalType::BOOLEAN);
		} else {
			detected_types.push_back(LogicalType::VARCHAR);
		}
	}

	// Each sample reproduces under its own type, but unifying can widen past that: `9007199254740993`
	// is an exact BIGINT and an inexact DOUBLE once `2.5` joins it. Check the type the column gets.
	auto column_type = GetMostSpecificType(detected_types);
	for (const auto &sample : samples) {
		if (options.exact_numeric && !sample.empty() && !NumericTypeReproduces(sample, column_type)) {
			return LogicalType::VARCHAR;
		}
	}
	return RestrictToAutoTypeCandidates(column_type, options);
}

LogicalType XMLSchemaInference::AllowedTemporalType(const XMLSchemaOptions &options, const LogicalType &type) {
	if (IsAutoTypeCandidate(options, type.id())) {
		return type;
	}
	// A date widens to TIMESTAMP, as read_csv's sniffer does. With TIMESTAMP excluded, a date or a zoneless
	// timestamp widens to TIMESTAMPTZ, read in the session time zone, as read_csv reads it (issue #242).
	if (type.id() == LogicalTypeId::DATE && IsAutoTypeCandidate(options, LogicalTypeId::TIMESTAMP)) {
		return LogicalType::TIMESTAMP;
	}
	if ((type.id() == LogicalTypeId::DATE || type.id() == LogicalTypeId::TIMESTAMP) && options.zone_casts &&
	    IsAutoTypeCandidate(options, LogicalTypeId::TIMESTAMP_TZ)) {
		return LogicalType::TIMESTAMP_TZ;
	}
	return LogicalType::INVALID;
}

bool XMLSchemaInference::IsAutoTypeCandidate(const XMLSchemaOptions &options, LogicalTypeId id) {
	if (options.auto_type_candidates.empty() || id == LogicalTypeId::VARCHAR) {
		return true;
	}
	return std::find(options.auto_type_candidates.begin(), options.auto_type_candidates.end(), id) !=
	       options.auto_type_candidates.end();
}

LogicalType XMLSchemaInference::RestrictToAutoTypeCandidates(const LogicalType &type, const XMLSchemaOptions &options) {
	if (options.auto_type_candidates.empty()) {
		return type;
	}
	return TypeVisitor::VisitReplace(type, [&options](const LogicalType &t) {
		switch (t.id()) {
		case LogicalTypeId::BOOLEAN:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::DOUBLE:
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIME:
		case LogicalTypeId::TIME_TZ:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_TZ:
			return IsAutoTypeCandidate(options, t.id()) ? t : LogicalType::VARCHAR;
		default:
			return t;
		}
	});
}

LogicalType XMLSchemaInference::InferNestedType(const ElementPattern &pattern,
                                                const std::unordered_map<std::string, ElementPattern> &all_patterns,
                                                const XMLSchemaOptions &options) {
	// If this element doesn't have children, it's not a nested type
	if (!pattern.has_children || pattern.child_element_counts.empty()) {
		return LogicalType::VARCHAR; // Fallback
	}

	XMLTier tier = pattern.GetTier();

	// Check if this is a homogeneous list (same-name children)
	if (pattern.all_children_same_name && pattern.child_element_counts.size() == 1) {
		// Homogeneous list - determine element type
		auto child_name = pattern.child_element_counts.begin()->first;
		auto child_pattern_iter = all_patterns.find(child_name);

		if (child_pattern_iter != all_patterns.end()) {
			const auto &child_pattern = child_pattern_iter->second;

			// Recursively determine child type
			LogicalType child_type;
			if (child_pattern.is_scalar) {
				std::string nested_fmt;
				child_type = InferTypeFromSamples(child_pattern.sample_values, options, nested_fmt);
			} else {
				// Recursive nested type
				child_type = InferNestedType(child_pattern, all_patterns, options);
			}

			return LogicalType::LIST(child_type);
		}
	} else if (pattern.all_children_different_name) {
		// Heterogeneous struct - different-name children
		child_list_t<LogicalType> struct_fields;

		for (const auto &child_pair : pattern.child_element_counts) {
			const auto &child_name = child_pair.first;
			auto child_pattern_iter = all_patterns.find(child_name);

			if (child_pattern_iter != all_patterns.end()) {
				const auto &child_pattern = child_pattern_iter->second;

				// Recursively determine child type
				LogicalType child_type;
				if (child_pattern.is_scalar) {
					std::string nested_fmt;
					child_type = InferTypeFromSamples(child_pattern.sample_values, options, nested_fmt);
				} else {
					// Recursive nested type
					child_type = InferNestedType(child_pattern, all_patterns, options);
				}

				struct_fields.push_back(make_pair(CompatMakeIdentifier(child_name), child_type));
			}
		}

		if (!struct_fields.empty()) {
			return LogicalType::STRUCT(struct_fields);
		}
	}

	// Fallback to VARCHAR (shouldn't happen with proper tier detection)
	return LogicalType::VARCHAR;
}

bool XMLSchemaInference::IsBoolean(const std::string &value) {
	std::string lower = StringUtil::Lower(value);
	return lower == "true" || lower == "false" || lower == "yes" || lower == "no" || lower == "1" || lower == "0" ||
	       lower == "on" || lower == "off";
}

// Under 'exact', a numeric type is a candidate only for text it reads back verbatim, so `007` and `1.10` stay
// VARCHAR rather than landing as 7 and 1.1. Under 'lenient', any text DuckDB's cast reads is a candidate.
bool XMLSchemaInference::IsInteger(const std::string &value, bool exact) {
	if (exact) {
		return NumericTypeReproduces(value, LogicalType::BIGINT);
	}
	int64_t result;
	return !value.empty() && TryCast::Operation(string_t(value), result, true);
}

bool XMLSchemaInference::IsDouble(const std::string &value, bool exact) {
	if (exact) {
		return NumericTypeReproduces(value, LogicalType::DOUBLE);
	}
	double result;
	// Strings like "inf" and "nan" parse as DOUBLE but are not numeric data
	return !value.empty() && TryCast::Operation(string_t(value), result, true) && std::isfinite(result);
}

// IsDate, IsTime, IsTimestamp removed — replaced by StrpTimeFormat candidate elimination in InferTypeFromSamples.

LogicalType XMLSchemaInference::ClassifyDatetimeFormat(const std::string &format) {
	bool has_date = false;
	bool has_time = false;
	bool has_tz = false;

	for (size_t i = 0; i < format.size(); i++) {
		if (format[i] == '%' && i + 1 < format.size()) {
			char spec = format[i + 1];
			switch (spec) {
			case 'Y':
			case 'y':
			case 'm':
			case 'd':
			case 'j':
			case 'U':
			case 'W':
			case 'G':
			case 'V':
			case 'u':
			case 'a':
			case 'A':
			case 'b':
			case 'B':
			case 'w':
			case 'x':
			case 'c':
				has_date = true;
				break;
			case 'H':
			case 'I':
			case 'M':
			case 'S':
			case 'f':
			case 'g':
			case 'p':
			case 'X':
			case 'n':
				has_time = true;
				break;
			case 'z':
			case 'Z':
				has_tz = true;
				has_time = true;
				break;
			default:
				break;
			}
			i++;
		}
	}

	if (has_date && has_time && has_tz)
		return LogicalType::TIMESTAMP_TZ;
	if (has_date && has_time)
		return LogicalType::TIMESTAMP;
	if (has_date)
		return LogicalType::DATE;
	if (has_time && has_tz)
		return LogicalType::TIME_TZ;
	if (has_time)
		return LogicalType::TIME;
	throw InvalidInputException("datetime_format '%s' does not specify a complete date, time, or timestamp.", format);
}

void XMLSchemaInference::ValidateDatetimeFormatString(const std::string &format) {
	StrpTimeFormat strp_format;
	string error = StrTimeFormat::ParseFormatSpecifier(format, strp_format);
	if (!error.empty()) {
		throw InvalidInputException("Invalid datetime_format '%s': %s", format, error);
	}
}

std::string XMLSchemaInference::GetElementXPath(const std::string &element_name, bool is_attribute,
                                                const std::string &attribute_name) {
	if (is_attribute) {
		return "//" + element_name + "/@" + attribute_name;
	} else {
		return "//" + element_name;
	}
}

LogicalType XMLSchemaInference::GetMostSpecificType(const std::vector<LogicalType> &types) {
	if (types.empty()) {
		return LogicalType::VARCHAR;
	}

	// Every type here was detected from one sample's TEXT, so the answer has to be a type
	// each sample's LEXEME can be read as -- not merely a type each detected type can be
	// cast to. Those differ for BOOLEAN: it implicitly casts to every numeric type, so
	// ForceMaxLogicalType answers INTEGER for {INTEGER, BOOLEAN}. But no integer lexeme
	// spells 'true', so the column bound INTEGER and the scan then failed on that value
	// (issue #160). A boolean lexeme mixed with anything else has no common lexical type:
	// widen to VARCHAR and keep both spellings, which is also what DuckDB's own CSV
	// sniffer answers for {1, true}.
	bool has_boolean = false;
	bool has_other = false;
	for (const auto &type : types) {
		if (type.id() == LogicalTypeId::BOOLEAN) {
			has_boolean = true;
		} else {
			has_other = true;
		}
	}
	if (has_boolean && has_other) {
		return LogicalType::VARCHAR;
	}

	// Use DuckDB's built-in type resolution which handles all type promotions
	// (INTEGER->DOUBLE, DATE->TIMESTAMP, etc.)
	LogicalType result = types[0];
	for (size_t i = 1; i < types.size(); i++) {
		result = CompatForceMaxLogicalType(result, types[i]);
	}

	return result;
}

LogicalType XMLSchemaInference::MergeXMLColumnType(const LogicalType &a, const LogicalType &b,
                                                   const std::string &text_key, bool exact_numeric) {
	if (a == b) {
		return a;
	}
	if (a.id() == LogicalTypeId::SQLNULL) {
		return b;
	}
	if (b.id() == LogicalTypeId::SQLNULL) {
		return a;
	}

	if (a.id() == LogicalTypeId::STRUCT && b.id() == LogicalTypeId::STRUCT) {
		auto &a_children = StructType::GetChildTypes(a);
		auto &b_children = StructType::GetChildTypes(b);

		// DuckDB STRUCT requires case-insensitive uniqueness of field names (LogicalType::Verify
		// asserts this), so we must merge case-insensitively. The first-seen casing wins.
		// WriteStructFromNode does case-insensitive matching against XML element names to keep
		// extraction consistent with this merge semantic.
		case_insensitive_map_t<idx_t> b_index;
		for (idx_t i = 0; i < b_children.size(); i++) {
			b_index[CompatIdentifierName(b_children[i].first)] = i;
		}

		child_list_t<LogicalType> merged;
		for (auto &ac : a_children) {
			auto it = b_index.find(CompatIdentifierName(ac.first));
			if (it == b_index.end()) {
				merged.emplace_back(ac.first, ac.second);
			} else {
				merged.emplace_back(
				    ac.first, MergeXMLColumnType(ac.second, b_children[it->second].second, text_key, exact_numeric));
				b_index.erase(it);
			}
		}
		// Append b-only fields in b's original order
		for (auto &bc : b_children) {
			auto it = b_index.find(CompatIdentifierName(bc.first));
			if (it != b_index.end()) {
				merged.emplace_back(bc.first, bc.second);
				b_index.erase(it);
			}
		}
		return LogicalType::STRUCT(std::move(merged));
	}

	if (a.id() == LogicalTypeId::LIST && b.id() == LogicalTypeId::LIST) {
		return LogicalType::LIST(
		    MergeXMLColumnType(ListType::GetChildType(a), ListType::GetChildType(b), text_key, exact_numeric));
	}

	// Complex-vs-non-matching collision: fall back to VARCHAR so textual data is preserved.
	auto is_complex = [](const LogicalType &t) {
		return t.id() == LogicalTypeId::STRUCT || t.id() == LogicalTypeId::LIST || t.id() == LogicalTypeId::MAP ||
		       t.id() == LogicalTypeId::ARRAY;
	};

	// Text plus attributes in one file, plain text in another: the scalar is the struct's text field.
	auto text_field_index = [&](const LogicalType &t) -> optional_idx {
		if (t.id() != LogicalTypeId::STRUCT) {
			return optional_idx();
		}
		auto &fields = StructType::GetChildTypes(t);
		for (idx_t i = 0; i < fields.size(); i++) {
			if (CompatIdentifierName(fields[i].first) == text_key) {
				return optional_idx(i);
			}
		}
		return optional_idx();
	};
	auto is_temporal = [](const LogicalType &t) {
		switch (t.id()) {
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIME:
		case LogicalTypeId::TIME_TZ:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::TIMESTAMP_SEC:
		case LogicalTypeId::TIMESTAMP_MS:
		case LogicalTypeId::TIMESTAMP_NS:
		case LogicalTypeId::TIMESTAMP_TZ:
			return true;
		default:
			return false;
		}
	};
	auto widen_text_field = [&](const LogicalType &struct_type, idx_t index, const LogicalType &scalar) {
		child_list_t<LogicalType> fields = StructType::GetChildTypes(struct_type);
		auto merged = MergeXMLColumnType(fields[index].second, scalar, text_key, exact_numeric);
		// The two files' dates may use different formats, and the union keeps no format for a field
		// inside a struct, so a temporal text field stays VARCHAR.
		fields[index].second = is_temporal(merged) ? LogicalType::VARCHAR : merged;
		return LogicalType::STRUCT(std::move(fields));
	};
	if (!is_complex(b)) {
		auto index = text_field_index(a);
		if (index.IsValid()) {
			return widen_text_field(a, index.GetIndex(), b);
		}
	}
	if (!is_complex(a)) {
		auto index = text_field_index(b);
		if (index.IsValid()) {
			return widen_text_field(b, index.GetIndex(), a);
		}
	}

	// Cardinality mismatch: an element occurring once infers as a scalar T, the same element
	// occurring 2+ times in another file infers as LIST<T>. Reconcile by treating the singleton
	// as a one-element list and widening the element types, so the union is LIST<T'> rather than
	// collapsing to VARCHAR and dropping rows. This applies when the singleton and the list's
	// element are compatible: the same complex kind (e.g. STRUCT vs LIST<STRUCT>) or both scalar.
	// A genuinely different shape such as STRUCT vs LIST<VARCHAR> is a true collision and falls
	// through to the VARCHAR fallback below.
	auto reconcilable = [&](const LogicalType &element, const LogicalType &singleton) {
		if (element.id() == LogicalTypeId::SQLNULL) {
			return true;
		}
		if (!is_complex(singleton) && text_field_index(element).IsValid()) {
			return true;
		}
		if (!is_complex(element) && text_field_index(singleton).IsValid()) {
			return true;
		}
		if (is_complex(element) || is_complex(singleton)) {
			return element.id() == singleton.id();
		}
		return true;
	};
	if (a.id() == LogicalTypeId::LIST && b.id() != LogicalTypeId::LIST) {
		auto &element = ListType::GetChildType(a);
		if (reconcilable(element, b)) {
			return LogicalType::LIST(MergeXMLColumnType(element, b, text_key, exact_numeric));
		}
	}
	if (b.id() == LogicalTypeId::LIST && a.id() != LogicalTypeId::LIST) {
		auto &element = ListType::GetChildType(b);
		if (reconcilable(element, a)) {
			return LogicalType::LIST(MergeXMLColumnType(a, element, text_key, exact_numeric));
		}
	}

	if (is_complex(a) || is_complex(b)) {
		return LogicalType::VARCHAR;
	}

	// Scalar/temporal/decimal: use the implicit-cast ladder when one exists.
	// ForceMaxLogicalType picks the higher-scored type when no cast path exists (e.g., DATE vs INTEGER
	// → DATE), which then throws ConversionException on the non-temporal file's rows. Verify both
	// sides have an implicit cast path to the candidate; otherwise fall back to VARCHAR to preserve
	// textual data. This avoids depending on TryGetMaxLogicalTypeUnchecked, which only exists on
	// newer DuckDB.
	// A BIGINT side may hold values past 2^53, which DOUBLE would round. Neither file's samples
	// reach the merge, so it cannot check them the way InferTypeFromSamples does within a file.
	// INTEGER values are always exact in a DOUBLE.
	auto is_bigint_and_double = [](const LogicalType &x, const LogicalType &y) {
		return x.id() == LogicalTypeId::BIGINT && y.id() == LogicalTypeId::DOUBLE;
	};
	if (exact_numeric && (is_bigint_and_double(a, b) || is_bigint_and_double(b, a))) {
		return LogicalType::VARCHAR;
	}
	// A DATE or TIMESTAMP file beside a TIMESTAMPTZ file widens to TIMESTAMPTZ below, as in read_csv. The
	// zoneless values read in the session time zone, as the cast reads them (issue #242). A TIME file beside a
	// TIMETZ file stays VARCHAR, as read_csv keeps that mix.
	auto is_zoneless_beside_zoned = [](const LogicalType &x, const LogicalType &y) {
		return y.id() == LogicalTypeId::TIME_TZ && x.id() == LogicalTypeId::TIME;
	};
	if (is_zoneless_beside_zoned(a, b) || is_zoneless_beside_zoned(b, a)) {
		return LogicalType::VARCHAR;
	}

	LogicalType candidate = CompatForceMaxLogicalType(a, b);
	auto castable = [&candidate](const LogicalType &t) {
		return t == candidate || CastRules::ImplicitCast(t, candidate) >= 0;
	};
	if (castable(a) && castable(b)) {
		return candidate;
	}
	return LogicalType::VARCHAR;
}

LogicalType XMLSchemaInference::ResolveUnknownTypes(const LogicalType &type) {
	return TypeVisitor::VisitReplace(
	    type, [](const LogicalType &t) { return t.id() == LogicalTypeId::SQLNULL ? LogicalType::VARCHAR : t; });
}

void XMLSchemaInference::ResolveUnknownTypes(std::vector<XMLColumnInfo> &columns) {
	for (auto &column : columns) {
		column.type = ResolveUnknownTypes(column.type);
	}
}

std::string XMLSchemaInference::AttributeNameFromColumn(const std::string &column_name,
                                                        const XMLSchemaOptions &options) {
	if (options.attr_mode == "prefixed" && !options.attr_prefix.empty() &&
	    column_name.size() > options.attr_prefix.size() &&
	    column_name.compare(0, options.attr_prefix.size(), options.attr_prefix) == 0) {
		return column_name.substr(options.attr_prefix.size());
	}
	return column_name;
}

// Cleaned text content of node, empty when it has none. An element holding a single text run is read in place,
// skipping the copy xmlNodeGetContent makes.
std::string XMLSchemaInference::CleanNodeText(xmlNodePtr node, bool preserve_whitespace) {
	if (node->type == XML_ELEMENT_NODE) {
		xmlNodePtr child = node->children;
		if (!child) {
			return "";
		}
		if (!child->next && (child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE)) {
			auto text = reinterpret_cast<const char *>(child->content);
			return text ? CleanTextContent(text, strlen(text), preserve_whitespace) : "";
		}
	}
	xmlChar *content = xmlNodeGetContent(node);
	if (!content) {
		return "";
	}
	auto text = reinterpret_cast<const char *>(content);
	std::string result = CleanTextContent(text, strlen(text), preserve_whitespace);
	xmlFree(content);
	return result;
}

bool XMLSchemaInference::IsXsiNilTrue(const char *value) {
	if (!value) {
		return false;
	}
	std::string trimmed = CleanTextContent(value, true);
	return trimmed == "true" || trimmed == "1";
}

void XMLSchemaInference::ApplyXsiNil(xmlDocPtr doc) {
	// The HTML parser never binds namespaces, so no attribute can be in the XSI namespace
	if (!doc || doc->type == XML_HTML_DOCUMENT_NODE) {
		return;
	}
	ApplyXsiNil(xmlDocGetRootElement(doc));
}

void XMLSchemaInference::ApplyXsiNil(xmlNodePtr root) {
	xmlNodePtr node = root;
	while (node) {
		bool descend = true;
		xmlAttrPtr nil_attr = xmlHasNsProp(node, BAD_CAST "nil", BAD_CAST XSI_NAMESPACE_URI);
		// xmlHasNsProp can also return a DTD attribute declaration, which is not on the node
		if (nil_attr && nil_attr->type == XML_ATTRIBUTE_NODE) {
			xmlChar *value = xmlNodeGetContent(reinterpret_cast<xmlNodePtr>(nil_attr));
			bool is_nil = IsXsiNilTrue(reinterpret_cast<const char *>(value));
			xmlFree(value);
			xmlRemoveProp(nil_attr);
			if (is_nil) {
				while (node->children) {
					xmlNodePtr child = node->children;
					xmlUnlinkNode(child);
					xmlFreeNode(child);
				}
				descend = false;
			}
		}

		// Walk element children only: an entity reference's children belong to the DTD
		xmlNodePtr next = nullptr;
		if (descend) {
			for (next = node->children; next && next->type != XML_ELEMENT_NODE; next = next->next) {
			}
		}
		while (!next && node && node != root) {
			for (next = node->next; next && next->type != XML_ELEMENT_NODE; next = next->next) {
			}
			if (!next) {
				node = node->parent;
			}
		}
		node = next;
	}
}

std::string XMLSchemaInference::CleanTextContent(const std::string &text, bool preserve_whitespace) {
	return CleanTextContent(text.data(), text.size(), preserve_whitespace);
}

std::string XMLSchemaInference::CleanTextContent(const char *text, size_t size, bool preserve_whitespace) {
	// UTF-8-safe trim: only strip ASCII whitespace.
	// We avoid StringUtil::Trim() because its RTrim has a `ch > 0` guard
	// that treats UTF-8 continuation bytes (negative as signed char) as
	// characters to erase, destroying entire non-ASCII strings (issue #64).
	auto is_ascii_space = [](unsigned char c) {
		return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
	};

	const char *begin = text;
	const char *end = begin + size;
	while (begin < end && is_ascii_space(static_cast<unsigned char>(*begin))) {
		begin++;
	}
	while (end > begin && is_ascii_space(static_cast<unsigned char>(end[-1]))) {
		end--;
	}
	if (begin == end) {
		return "";
	}

	// Both paths append whole runs between the bytes they rewrite rather than one byte at a time.
	std::string result;
	result.reserve(static_cast<size_t>(end - begin));
	if (preserve_whitespace) {
		// Preserve internal whitespace, normalize CRLF/CR to LF (XML 1.0 §2.11)
		const char *p = begin;
		while (p < end) {
			auto cr = static_cast<const char *>(memchr(p, '\r', static_cast<size_t>(end - p)));
			if (!cr) {
				result.append(p, static_cast<size_t>(end - p));
				break;
			}
			result.append(p, static_cast<size_t>(cr - p));
			result += '\n';
			p = cr + 1;
			// Skip LF after CR (CRLF pair)
			if (p < end && *p == '\n') {
				p++;
			}
		}
		return result;
	}

	// Collapse runs of ASCII whitespace to a single space (original behavior). The trimmed range
	// starts and ends with a non-space byte.
	const char *p = begin;
	while (p < end) {
		const char *run = p;
		while (p < end && !is_ascii_space(static_cast<unsigned char>(*p))) {
			p++;
		}
		result.append(run, static_cast<size_t>(p - run));
		if (p < end) {
			result += ' ';
			while (p < end && is_ascii_space(static_cast<unsigned char>(*p))) {
				p++;
			}
		}
	}
	return result;
}

// The attribute a column reads, or "" when it reads only elements (an attribute name is never empty).
// 'prefixed': only an attr_prefix column reads an attribute, so <row id="7"><id>5</id> gives @id = 7
// and id = 5. 'columns': a column reads the same-name attribute, unless inference renamed a clash so
// that the attribute has its own attr_prefix column; that column reads it and the bare one does not.
static bool StartsWithAttrPrefix(const std::string &column_name, const XMLSchemaOptions &options) {
	const std::string &prefix = options.attr_prefix;
	return !prefix.empty() && column_name.size() > prefix.size() && column_name.compare(0, prefix.size(), prefix) == 0;
}

template <class HAS_COLUMN>
static std::string AttributeForColumn(const std::string &column_name, const XMLSchemaOptions &options,
                                      HAS_COLUMN has_column) {
	const std::string &prefix = options.attr_prefix;
	bool prefixed_name = StartsWithAttrPrefix(column_name, options);
	if (options.attr_mode == "discard") {
		return "";
	}
	if (options.attr_mode == "prefixed") {
		if (prefix.empty()) {
			return column_name;
		}
		return prefixed_name ? column_name.substr(prefix.size()) : "";
	}
	if (options.attr_mode == "columns" && !prefix.empty()) {
		if (prefixed_name && has_column(column_name.substr(prefix.size()))) {
			return column_name.substr(prefix.size());
		}
		if (has_column(prefix + column_name)) {
			return "";
		}
	}
	return column_name;
}

idx_t XMLSchemaInference::WriteRecord(xmlNodePtr record, const std::vector<XMLColumnInfo> &schema, int remaining_depth,
                                      const XMLSchemaOptions &options, DataChunk &out, idx_t col, idx_t row,
                                      const std::vector<idx_t> *projection) {
	// AttributeForColumn looks up other columns only when one starts with attr_prefix (a renamed clash)
	bool any_prefixed_column = false;
	for (const auto &column : schema) {
		any_prefixed_column = any_prefixed_column || StartsWithAttrPrefix(column.name, options);
	}

	// If remaining_depth < 0, serialize the record as XML into the first schema column
	if (remaining_depth < 0) {
		if (projection) {
			// Without a projection the caller NULLs the columns after the first; do the same here
			const idx_t end = MinValue<idx_t>(col + projection->size(), out.ColumnCount());
			for (idx_t k = 0; col + k < end; k++) {
				const idx_t schema_idx = (*projection)[k];
				if (schema_idx == 0) {
					WriteRecord(record, schema, remaining_depth, options, out, col + k, row);
				} else if (schema_idx != DConstants::INVALID_INDEX) {
					FlatVector::SetNull(out.data[col + k], row, true);
				}
			}
			return end;
		}
		if (col >= out.ColumnCount()) {
			return col;
		}
		auto &column_out = out.data[col];
		xmlBufferPtr buffer = xmlBufferCreate();
		if (buffer) {
			xmlNodeDump(buffer, record->doc, record, 0, 1);
			const xmlChar *content = xmlBufferContent(buffer);
			if (content) {
				std::string xml_string((const char *)content);
				column_out.SetValue(row, Value(xml_string));
			} else {
				column_out.SetValue(row, Value()); // NULL
			}
			xmlBufferFree(buffer);
		} else {
			column_out.SetValue(row, Value()); // NULL
		}
		return col + 1;
	}

	const idx_t end = MinValue<idx_t>(col + (projection ? projection->size() : schema.size()), out.ColumnCount());
	for (idx_t k = 0; col + k < end; k++) {
		const idx_t schema_idx = projection ? (*projection)[k] : k;
		if (schema_idx == DConstants::INVALID_INDEX) {
			continue;
		}
		const auto &column = schema[schema_idx];
		auto &column_out = out.data[col + k];
		Value value;
		bool written = false;

		if (column.is_attribute) {
			// Extract attribute value (strip attr_prefix in 'prefixed' mode, and from a renamed clash)
			std::string attr_name = AttributeForColumn(column.name, options, [&](const std::string &name) {
				if (!any_prefixed_column) {
					return false;
				}
				for (const auto &other : schema) {
					if (other.name == name) {
						return true;
					}
				}
				return false;
			});

			xmlChar *attr_value = attr_name.empty() ? nullptr : xmlGetProp(record, (const xmlChar *)attr_name.c_str());
			if (attr_value) {
				std::string str_value = (const char *)attr_value;
				xmlFree(attr_value);
				WriteConverted(str_value, column.type, column_out, row, options, column.winning_datetime_format);
				written = true;
			} else {
				value = Value(); // NULL
			}
		} else {
			// Extract element text content
			xmlNodePtr child = record->children;
			std::string element_text;

			// Special handling for LIST columns - collect ALL matching children
			if (column.type.id() == LogicalTypeId::LIST) {
				WriteChildList(record, column.name, column.type, column_out, row, options,
				               column.winning_datetime_format);
				continue;
			}

			while (child) {
				if (child->type == XML_ELEMENT_NODE &&
				    xmlStrcmp(child->name, (const xmlChar *)column.name.c_str()) == 0) {
					// Check if this element has child elements (container) or just text
					bool has_element_children = false;
					for (xmlNodePtr grandchild = child->children; grandchild; grandchild = grandchild->next) {
						if (grandchild->type == XML_ELEMENT_NODE) {
							has_element_children = true;
							break;
						}
					}

					if (has_element_children) {
						// Container element - check for structured types first
						if (column.type.id() == LogicalTypeId::STRUCT) {
							WriteNodeValue(child, column.type, column_out, row, options,
							               column.winning_datetime_format);
							written = true;
							break;
						}

						// Check for XML[] type
						if (XMLTypes::IsXMLArrayType(column.type)) {
							value = ExtractXMLArrayFromNode(child);
							element_text = "";
							break;
						}

						// Fall back to XML/XMLFragment format for unstructured types
						bool use_fragment = (column.type.HasAlias() && column.type.GetAlias() == "xmlfragment");

						if (use_fragment) {
							xmlBufferPtr buffer = xmlBufferCreate();
							if (buffer) {
								for (xmlNodePtr grandchild = child->children; grandchild;
								     grandchild = grandchild->next) {
									if (grandchild->type == XML_ELEMENT_NODE) {
										xmlNodeDump(buffer, grandchild->doc, grandchild, 0, 1);
									}
								}
								const xmlChar *content = xmlBufferContent(buffer);
								if (content) {
									element_text = std::string((const char *)content);
								}
								xmlBufferFree(buffer);
							}
						} else {
							xmlBufferPtr buffer = xmlBufferCreate();
							if (buffer) {
								xmlNodeDump(buffer, child->doc, child, 0, 1);
								const xmlChar *content = xmlBufferContent(buffer);
								if (content) {
									element_text = std::string((const char *)content);
								}
								xmlBufferFree(buffer);
							}
						}
					} else {
						// Leaf element - return text content
						element_text = CleanNodeText(child, options.preserve_whitespace);
					}
					break;
				}
				child = child->next;
			}

			// Only convert text value if we haven't already extracted a structured value
			if (!written && value.IsNull()) {
				WriteConverted(element_text, column.type, column_out, row, options, column.winning_datetime_format);
				written = true;
			}
		}

		if (!written) {
			column_out.SetValue(row, value);
		}
	}

	return MaxValue<idx_t>(col, end);
}

// Reads the first row's leading columns back as Values for parse_xml, which buffers a whole document.
static std::vector<Value> ReadFirstRow(DataChunk &chunk, idx_t column_count) {
	CompatSetOutputCardinality(chunk, 1);
	std::vector<Value> row;
	for (idx_t col = 0; col < column_count; col++) {
		row.push_back(chunk.GetValue(col, 0));
	}
	return row;
}

std::vector<std::vector<Value>> XMLSchemaInference::ExtractData(const std::string &xml_content,
                                                                const XMLSchemaOptions &options) {
	std::vector<std::vector<Value>> rows;

	// First, infer the schema to know what columns we need to extract
	auto schema = InferSchema(xml_content, options);

	if (schema.empty()) {
		return rows; // No data to extract
	}

	// Parse document using appropriate parser based on opaque type name
	bool is_html = (options.opaque_type_name == "HTML");
	XMLDocRAII doc(xml_content, is_html, options.html_input);
	if (!doc.IsValid()) {
		return rows; // Invalid document
	}

	ApplyXsiNil(doc.doc);
	xmlNodePtr root = xmlDocGetRootElement(doc.doc);
	if (!root) {
		return rows; // No root element
	}

	// Use same record identification logic as InferSchema
	std::vector<xmlNodePtr> record_elements = IdentifyRecordElements(doc, root, options);

	// Calculate remaining depth (same logic as InferSchema)
	int effective_depth = options.max_depth;
	if (effective_depth > 20 || effective_depth < 0) {
		effective_depth = 20;
	}
	int remaining_depth = effective_depth - 2;

	vector<LogicalType> types;
	for (const auto &column : schema) {
		types.push_back(column.type);
	}
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), types, 1);
	for (xmlNodePtr record : record_elements) {
		chunk.Reset();
		rows.push_back(ReadFirstRow(chunk, WriteRecord(record, schema, remaining_depth, options, chunk, 0, 0)));
	}

	return rows;
}

idx_t XMLSchemaInference::WriteRecordWithSchema(xmlNodePtr record, const std::vector<std::string> &column_names,
                                                const std::vector<LogicalType> &column_types,
                                                const XMLSchemaOptions &options,
                                                const std::vector<std::string> &column_datetime_formats, DataChunk &out,
                                                idx_t col, idx_t row, const std::vector<idx_t> *projection) {
	// AttributeForColumn looks up other columns only when one starts with attr_prefix (a renamed clash)
	bool any_prefixed_column = false;
	for (const auto &name : column_names) {
		any_prefixed_column = any_prefixed_column || StartsWithAttrPrefix(name, options);
	}

	const idx_t end = MinValue<idx_t>(col + (projection ? projection->size() : column_names.size()), out.ColumnCount());
	for (idx_t k = 0; col + k < end; k++) {
		const idx_t col_idx = projection ? (*projection)[k] : k;
		if (col_idx == DConstants::INVALID_INDEX) {
			continue;
		}
		const auto &column_name = column_names[col_idx];
		const auto &column_type = column_types[col_idx];
		const std::string &col_fmt = (col_idx < column_datetime_formats.size()) ? column_datetime_formats[col_idx] : "";
		auto &column_out = out.data[col + k];
		Value value;
		bool written = false;

		// First check if it's an attribute (see AttributeForColumn). attr_mode='discard' ignores
		// attributes, so a column can only come from an element.
		std::string attr_name = AttributeForColumn(column_name, options, [&](const std::string &name) {
			return any_prefixed_column &&
			       std::find(column_names.begin(), column_names.end(), name) != column_names.end();
		});
		xmlChar *attr_value = attr_name.empty() ? nullptr : xmlGetProp(record, (const xmlChar *)attr_name.c_str());
		if (attr_value) {
			std::string str_value = (const char *)attr_value;
			xmlFree(attr_value);
			WriteConverted(str_value, column_type, column_out, row, options, col_fmt);
			written = true;
		} else {
			// Special handling for LIST columns - collect ALL matching children
			if (column_type.id() == LogicalTypeId::LIST) {
				WriteChildList(record, column_name, column_type, column_out, row, options, col_fmt);
				continue;
			}

			// Look for child element with matching name (non-LIST types)
			xmlNodePtr child = record->children;
			while (child) {
				if (child->type == XML_ELEMENT_NODE &&
				    xmlStrcmp(child->name, (const xmlChar *)column_name.c_str()) == 0) {
					if (!col_fmt.empty()) {
						// Has a datetime format: extract raw text and convert with format
						value = ConvertToValue(CleanNodeText(child, options.preserve_whitespace), column_type, options,
						                       col_fmt);
					} else {
						// No format: use standard recursive extraction
						WriteNodeValue(child, column_type, column_out, row, options, col_fmt);
						written = true;
					}
					break;
				}
				child = child->next;
			}

			// If no matching child found, a column named after the record reads the record itself, but only when it
			// is the whole schema: inference makes that column when max_depth leaves no room inside records, or the
			// user declares it. Beside other columns it came from a child of that name: without one, it is NULL.
			if (child == nullptr) {
				std::string record_name = (const char *)record->name;
				if (record_name == column_name && column_names.size() == 1) {
					WriteNodeValue(record, column_type, column_out, row, options, col_fmt);
					written = true;
				} else {
					value = Value(column_type); // NULL for truly missing columns
				}
			}
		}

		if (!written) {
			column_out.SetValue(row, value);
		}
	}

	return MaxValue<idx_t>(col, end);
}

std::vector<std::vector<Value>>
XMLSchemaInference::ExtractDataWithSchema(const std::string &xml_content, const std::vector<std::string> &column_names,
                                          const std::vector<LogicalType> &column_types, const XMLSchemaOptions &options,
                                          const std::vector<std::string> &column_datetime_formats) {
	std::vector<std::vector<Value>> rows;

	if (column_names.size() != column_types.size()) {
		return rows; // Mismatch in schema specification
	}

	if (column_names.empty()) {
		return rows; // No columns to extract
	}

	// Parse document using appropriate parser based on opaque type name
	bool is_html = (options.opaque_type_name == "HTML");
	XMLDocRAII doc(xml_content, is_html, options.html_input);
	if (!doc.IsValid()) {
		return rows; // Invalid document
	}

	ApplyXsiNil(doc.doc);
	xmlNodePtr root = xmlDocGetRootElement(doc.doc);
	if (!root) {
		return rows; // No root element
	}

	// Use same record identification logic as InferSchema/ExtractData
	std::vector<xmlNodePtr> record_elements = IdentifyRecordElements(doc, root, options);

	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), vector<LogicalType>(column_types.begin(), column_types.end()), 1);
	for (xmlNodePtr record : record_elements) {
		chunk.Reset();
		auto end =
		    WriteRecordWithSchema(record, column_names, column_types, options, column_datetime_formats, chunk, 0, 0);
		rows.push_back(ReadFirstRow(chunk, end));
	}

	return rows;
}

// TODO(#38): ParseFormatSpecifier is called per-row when datetime_format is non-empty.
// The XML parsing bottleneck is much larger than format compilation, so this is acceptable
// for now. If profiling shows this matters, consider a format-string-to-StrpTimeFormat cache.
Value XMLSchemaInference::ConvertToValue(const std::string &text, const LogicalType &target_type,
                                         const XMLSchemaOptions &options, const std::string &datetime_format) {
	if (text.empty()) {
		return Value(); // NULL value
	}

	if (IsNullString(text, options)) {
		return Value(); // NULL value - matches nullstr parameter
	}

	try {
		switch (target_type.id()) {
		case LogicalTypeId::BOOLEAN: {
			std::string lower = text;
			std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
			if (lower == "true" || lower == "yes" || lower == "1" || lower == "on") {
				return Value::BOOLEAN(true);
			} else if (lower == "false" || lower == "no" || lower == "0" || lower == "off") {
				return Value::BOOLEAN(false);
			}
			return XmlUncastableValue(text, target_type, options);
		}
		case LogicalTypeId::INTEGER: {
			if (options.lossless_numeric_text && !NumericTypeReproduces(text, target_type)) {
				return XmlUncastableValue(text, target_type, options);
			}
			int32_t int_result;
			if (TryCast::Operation(string_t(text), int_result, false)) {
				return Value::INTEGER(int_result);
			}
			return XmlUncastableValue(text, target_type, options);
		}
		case LogicalTypeId::BIGINT: {
			if (options.lossless_numeric_text && !NumericTypeReproduces(text, target_type)) {
				return XmlUncastableValue(text, target_type, options);
			}
			int64_t bigint_result;
			if (TryCast::Operation(string_t(text), bigint_result, false)) {
				return Value::BIGINT(bigint_result);
			}
			return XmlUncastableValue(text, target_type, options);
		}
		case LogicalTypeId::DOUBLE: {
			if (options.lossless_numeric_text && !NumericTypeReproduces(text, target_type)) {
				return XmlUncastableValue(text, target_type, options);
			}
			double double_result;
			if (TryCast::Operation(string_t(text), double_result, false)) {
				return Value::DOUBLE(double_result);
			}
			return XmlUncastableValue(text, target_type, options);
		}
		case LogicalTypeId::DATE: {
			if (!datetime_format.empty()) {
				StrpTimeFormat strp_format;
				StrTimeFormat::ParseFormatSpecifier(datetime_format, strp_format);
				date_t result;
				if (strp_format.TryParseDate(text.c_str(), text.size(), result)) {
					return Value::DATE(result);
				}
				throw ConversionException("Could not parse '%s' as DATE with format '%s'", text, datetime_format);
			}
			// No format was threaded in -- a nested field or LIST element, whose winning format
			// inference computed and discarded. Default ISO parsing alone would contradict the
			// decision inference made from the candidate list, so consult that same list when it
			// fails (issue #159). Values that already parse are unaffected.
			try {
				return Value::DATE(Date::FromString(text));
			} catch (...) {
				Value fallback;
				std::string ambiguous;
				if (TryParseTemporalWithCandidates(text, target_type, options, fallback, &ambiguous)) {
					return fallback;
				}
				ThrowIfAmbiguousTemporal(text, target_type, ambiguous);
				throw;
			}
		}
		case LogicalTypeId::TIMESTAMP: {
			if (!datetime_format.empty()) {
				StrpTimeFormat strp_format;
				StrTimeFormat::ParseFormatSpecifier(datetime_format, strp_format);
				timestamp_t result;
				if (strp_format.TryParseTimestamp(text.c_str(), text.size(), result)) {
					return Value::TIMESTAMP(result);
				}
				throw ConversionException("Could not parse '%s' as TIMESTAMP with format '%s'", text, datetime_format);
			}
			// See the DATE branch: fall back to the candidate list inference used (issue #159).
			try {
				RejectUnresolvedTimezoneName(text, target_type);
				return Value::TIMESTAMP(Timestamp::FromString(text, false));
			} catch (...) {
				Value fallback;
				std::string ambiguous;
				if (TryParseTemporalWithCandidates(text, target_type, options, fallback, &ambiguous)) {
					return fallback;
				}
				ThrowIfAmbiguousTemporal(text, target_type, ambiguous);
				throw;
			}
		}
		case LogicalTypeId::TIMESTAMP_TZ: {
			if (!datetime_format.empty()) {
				StrpTimeFormat strp_format;
				StrTimeFormat::ParseFormatSpecifier(datetime_format, strp_format);
				StrpTimeFormat::ParseResult parse_result;
				if (strp_format.Parse(text.c_str(), text.size(), parse_result)) {
					Value zoned;
					if (TryParseResultToTimestampTZ(strp_format, parse_result, options, zoned)) {
						return zoned;
					}
					if (!parse_result.tz.empty()) {
						ThrowUnresolvedZoneName(text, parse_result.tz);
					}
				}
				throw ConversionException("Could not parse '%s' as TIMESTAMPTZ with format '%s'", text,
				                          datetime_format);
			}
			// See the DATE branch: fall back to the candidate list inference used (issue #159).
			try {
				Value zoned;
				if (TryReadTimestampTZWithoutOffset(text, options, zoned)) {
					return zoned;
				}
				RejectUnresolvedTimezoneName(text, target_type);
				// Apply a numeric offset, as DuckDB's cast does. Without zone casts, zoneless text reads as UTC.
				return Value::TIMESTAMPTZ(timestamp_tz_t(Timestamp::FromString(text, true)));
			} catch (...) {
				Value fallback;
				std::string ambiguous;
				if (TryParseTemporalWithCandidates(text, target_type, options, fallback, &ambiguous)) {
					return fallback;
				}
				ThrowIfAmbiguousTemporal(text, target_type, ambiguous);
				throw;
			}
		}
		case LogicalTypeId::TIME: {
			if (!datetime_format.empty()) {
				StrpTimeFormat strp_format;
				StrTimeFormat::ParseFormatSpecifier(datetime_format, strp_format);
				StrpTimeFormat::ParseResult parse_result;
				if (strp_format.Parse(text.c_str(), text.size(), parse_result)) {
					dtime_t time_result;
					if (parse_result.TryToTime(time_result)) {
						return Value::TIME(time_result);
					}
				}
				throw ConversionException("Could not parse '%s' as TIME with format '%s'", text, datetime_format);
			}
			// #102: empty datetime_format (e.g. an explicit TIME column) — parse via DuckDB's default
			// cast and route failures through the chokepoint instead of returning a VARCHAR Value that
			// would abort at the typed output column.
			dtime_t time_result;
			if (TryParseTimeOfDay(text, time_result)) {
				return Value::TIME(time_result);
			}
			// See the DATE branch: fall back to the candidate list inference used (issue #159).
			Value time_fallback;
			if (TryParseTemporalWithCandidates(text, target_type, options, time_fallback)) {
				return time_fallback;
			}
			return XmlUncastableValue(text, target_type, options);
		}
		case LogicalTypeId::TIME_TZ: {
			if (!datetime_format.empty()) {
				StrpTimeFormat strp_format;
				StrTimeFormat::ParseFormatSpecifier(datetime_format, strp_format);
				StrpTimeFormat::ParseResult parse_result;
				Value zoned;
				if (strp_format.Parse(text.c_str(), text.size(), parse_result) &&
				    TryParseResultToTimeTZ(strp_format, parse_result, options, zoned)) {
					return zoned;
				}
				throw ConversionException("Could not parse '%s' as TIMETZ with format '%s'", text, datetime_format);
			}
			// Read as ::TIMETZ reads it: an offset is kept, and with ICU a zoneless time takes the session zone's
			// offset (issue #242).
			Value zoned;
			if (options.zone_casts && options.zone_casts->TryCast(text, target_type, zoned)) {
				return zoned;
			}
			// #102: empty datetime_format — parse via DuckDB's default cast and route failures through
			// the chokepoint instead of returning a VARCHAR Value.
			dtime_tz_t timetz_result;
			if (TryCast::Operation(string_t(text), timetz_result, false)) {
				return Value::TIMETZ(timetz_result);
			}
			// DuckDB's offset parser takes only ±HH[:MM[:SS]], so a 'Z' or 'UTC' suffix is read here.
			std::string bare_time;
			dtime_t utc_time;
			if (StripUtcDesignator(text, bare_time) && TryCast::Operation(string_t(bare_time), utc_time, true)) {
				return Value::TIMETZ(dtime_tz_t(utc_time, 0));
			}
			// See the DATE branch: fall back to the candidate list inference used (issue #159).
			Value timetz_fallback;
			if (TryParseTemporalWithCandidates(text, target_type, options, timetz_fallback)) {
				return timetz_fallback;
			}
			return XmlUncastableValue(text, target_type, options);
		}
		case LogicalTypeId::VARCHAR:
			return Value(text);
		default: {
			// A declared type with no branch above, such as DECIMAL or UUID. Cast here, so a failure gets the
			// ignore_errors NULL instead of failing later as the vector is written.
			// Only a failed cast becomes NULL. Out of memory and internal errors still raise.
			try {
				return Value(text).DefaultCastAs(target_type);
			} catch (std::exception &e) {
				auto type = ErrorData(e).Type();
				if (options.ignore_errors &&
				    (type == ExceptionType::CONVERSION || type == ExceptionType::INVALID_INPUT)) {
					return Value(target_type);
				}
				throw;
			}
		}
		}
	} catch (ConversionException &) {
		// A typed parse failure (e.g. DATE/TIMESTAMP). Under ignore_errors drop to NULL instead of
		// aborting the whole scan; otherwise surface the original conversion error.
		if (options.ignore_errors && target_type.id() != LogicalTypeId::VARCHAR) {
			return Value(target_type);
		}
		throw;
	} catch (InvalidInputException &) {
		// Our own #102 error from XmlUncastableValue() (thrown from a typed branch above) — it is
		// already actionable, so propagate it as-is rather than re-entering the chokepoint.
		throw;
	} catch (...) {
		// VARCHAR target keeps the text; a typed target routes through the #102 chokepoint rather
		// than returning a VARCHAR Value that would abort when written into the typed output column.
		if (target_type.id() == LogicalTypeId::VARCHAR) {
			return Value(text);
		}
		return XmlUncastableValue(text, target_type, options);
	}
}

Value XMLSchemaInference::ConvertToValuePublic(const std::string &text, const LogicalType &target_type,
                                               const XMLSchemaOptions &options, const std::string &datetime_format) {
	return ConvertToValue(text, target_type, options, datetime_format);
}

void XMLSchemaInference::WriteNodeValue(xmlNodePtr node, const LogicalType &target_type, Vector &out, idx_t row,
                                        const XMLSchemaOptions &options, const std::string &datetime_format) {
	if (!node) {
		out.SetValue(row, Value());
		return;
	}
	switch (target_type.id()) {
	case LogicalTypeId::LIST:
		// The column's winning format applies to its elements too (issue #159).
		WriteListFromNode(node, target_type, out, row, options, datetime_format);
		return;
	case LogicalTypeId::STRUCT:
		WriteStructFromNode(node, target_type, out, row, options, datetime_format);
		return;
	default:
		WriteScalarFromNode(node, target_type, out, row, options, datetime_format);
	}
}

void XMLSchemaInference::WriteConverted(const std::string &text, const LogicalType &target_type, Vector &out, idx_t row,
                                        const XMLSchemaOptions &options, const std::string &datetime_format) {
	// A plain VARCHAR needs no conversion, so it skips the Value. Aliased VARCHARs such as XML keep the cast, and
	// invalid UTF-8 goes through Value, which raises the error.
	if (target_type.id() != LogicalTypeId::VARCHAR || target_type.HasAlias() ||
	    out.GetType().id() != LogicalTypeId::VARCHAR || out.GetType().HasAlias() ||
	    !Value::StringIsValid(text.c_str(), text.size())) {
		out.SetValue(row, ConvertToValue(text, target_type, options, datetime_format));
		return;
	}
	if (text.empty() || IsNullString(text, options)) {
		FlatVector::SetNull(out, row, true);
		return;
	}
	CompatFlatData<string_t>(out)[row] = StringVector::AddString(out, text);
	CompatFlatValidity(out).SetValid(row);
}

void XMLSchemaInference::WriteScalarFromNode(xmlNodePtr node, const LogicalType &target_type, Vector &out, idx_t row,
                                             const XMLSchemaOptions &options, const std::string &datetime_format) {
	// For primitive types, extract text content and convert.
	// When target is VARCHAR and the node has element children (e.g., the column was widened
	// from STRUCT to VARCHAR by union_by_name), serialize the XML fragment instead of
	// concatenating descendant text. Without this, structured payloads collapse to joined text.
	if (target_type.id() == LogicalTypeId::VARCHAR) {
		bool has_element_children = false;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				has_element_children = true;
				break;
			}
		}
		if (has_element_children) {
			xmlBufferPtr buffer = xmlBufferCreate();
			if (buffer) {
				// Dump element children plus any real text content (mixed content like
				// "foo <b/> bar"). Skip whitespace-only text nodes that libxml2 inserts
				// between elements during pretty-print parsing, and use format=0 to avoid
				// re-adding pretty-print whitespace.
				for (xmlNodePtr child = node->children; child; child = child->next) {
					if (child->type == XML_TEXT_NODE && xmlIsBlankNode(child)) {
						continue;
					}
					xmlNodeDump(buffer, child->doc, child, 0, 0);
				}
				const xmlChar *content = xmlBufferContent(buffer);
				std::string fragment = content ? (const char *)content : "";
				xmlBufferFree(buffer);
				WriteConverted(fragment, target_type, out, row, options, datetime_format);
				return;
			}
		}
	}
	WriteConverted(CleanNodeText(node, options.preserve_whitespace), target_type, out, row, options, datetime_format);
}

// True when the node has an attribute or child element named name (child elements match case-insensitively,
// like the field lookup in WriteStructFromNode).
static bool HasAttributeOrChildNamed(xmlNodePtr node, const std::string &name) {
	if (xmlHasProp(node, (const xmlChar *)name.c_str())) {
		return true;
	}
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE && xmlStrcasecmp(child->name, (const xmlChar *)name.c_str()) == 0) {
			return true;
		}
	}
	return false;
}

// Whether a text_key field missing from this node as an attribute or child holds the node's own
// text. A text_key that is a legal XML name ('_text', 'text') may instead name a child element that
// this instance omits, so it reads the node's text only when that text is its own: direct text, or
// no element children for xmlNodeGetContent to borrow from. The default '#text' can't be a name.
static bool IsOwnTextField(xmlNodePtr node, const std::string &text_key) {
	if (xmlValidateNCName((const xmlChar *)text_key.c_str(), 0) != 0) {
		return true;
	}
	if (HasDirectText(node)) {
		return true;
	}
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			return false;
		}
	}
	return true;
}

// The attribute a STRUCT field reads, or "" when it reads only child elements. CollectAttributeNames gives an attribute
// named like a child element the field attr_prefix + name, so field X reads only the child when field @X exists, and
// field @X reads attribute X. attribute_only is set for @X: a child element named @X cannot exist. any_prefixed_field
// says whether any field starts with attr_prefix: without one there is no clash, so no field lookup is needed.
static std::string StructFieldAttribute(const std::string &field_name, const child_list_t<LogicalType> &fields,
                                        const XMLSchemaOptions &options, bool any_prefixed_field,
                                        bool &attribute_only) {
	attribute_only = false;
	if (options.attr_mode == "discard") {
		return "";
	}
	const std::string &prefix = options.attr_prefix;
	if (prefix.empty() || !any_prefixed_field) {
		return field_name;
	}
	auto has_field = [&](const std::string &name) {
		for (const auto &field : fields) {
			if (StringUtil::CIEquals(CompatIdentifierName(field.first), name)) {
				return true;
			}
		}
		return false;
	};
	if (StartsWithAttrPrefix(field_name, options) && has_field(field_name.substr(prefix.size()))) {
		attribute_only = true;
		return field_name.substr(prefix.size());
	}
	if (has_field(prefix + field_name)) {
		return "";
	}
	return field_name;
}

void XMLSchemaInference::WriteStructFromNode(xmlNodePtr node, const LogicalType &struct_type, Vector &out, idx_t row,
                                             const XMLSchemaOptions &options, const std::string &datetime_format) {
	CompatFlatValidity(out).SetValid(row);
	auto &struct_children = StructType::GetChildTypes(struct_type);
	bool any_prefixed_field = false;
	for (const auto &field : struct_children) {
		any_prefixed_field = any_prefixed_field || StartsWithAttrPrefix(CompatIdentifierName(field.first), options);
	}
	for (idx_t field_idx = 0; field_idx < struct_children.size(); field_idx++) {
		const auto &field_type = struct_children[field_idx].second;
		auto &field_out = CompatStructGetField(out, field_idx);
		bool found = false;

		// The text_key field (inference names it from options.text_key) holds the node's own text,
		// unless a custom text_key matches an attribute or child element, which then fills the field
		// field_name is the struct child's key: std::string on the v1.5 line and
		// duckdb::Identifier on v2.0, where it will not bind to a `const std::string&`
		// parameter. CompatIdentifierName reads the raw name out of either (the string
		// overload is a pass-through), so both helpers take a plain name on both lines.
		const auto &field_name_str = CompatIdentifierName(struct_children[field_idx].first);
		bool attribute_only;
		std::string attr_name =
		    StructFieldAttribute(field_name_str, struct_children, options, any_prefixed_field, attribute_only);
		if (field_name_str == options.text_key && !HasAttributeOrChildNamed(node, field_name_str) &&
		    IsOwnTextField(node, field_name_str)) {
			std::string text = CleanNodeText(node, options.preserve_whitespace);
			if (!text.empty()) {
				WriteConverted(text, field_type, field_out, row, options, datetime_format);
				found = true;
			}
		}
		// Check if this field is an attribute on the node itself (see StructFieldAttribute)
		else if (xmlChar *attr_value =
		             attr_name.empty() ? nullptr : xmlGetProp(node, (const xmlChar *)attr_name.c_str())) {
			std::string str_value = (const char *)attr_value;
			WriteConverted(str_value, field_type, field_out, row, options, datetime_format);
			xmlFree(attr_value);
			found = true;
		} else if (!attribute_only) {
			// Look for child element(s) with matching name. Match case-insensitively because
			// DuckDB STRUCTs enforce case-insensitive uniqueness of field names. Cross-file
			// union_by_name widening (MergeXMLColumnType) keeps the first-seen casing, so an
			// XML element from another file with a different case must still resolve to it.
			// A LIST field collects every matching child, any other field takes the first.
			const bool is_list = field_type.id() == LogicalTypeId::LIST;
			const idx_t list_start = is_list ? ListVector::GetListSize(field_out) : 0;
			for (xmlNodePtr child = node->children; child; child = child->next) {
				if (child->type != XML_ELEMENT_NODE ||
				    xmlStrcasecmp(child->name, (const xmlChar *)field_name_str.c_str()) != 0) {
					continue;
				}
				found = true;
				if (!is_list) {
					WriteNodeValue(child, field_type, field_out, row, options, datetime_format);
					break;
				}
				AppendListItems(child, ListType::GetChildType(field_type), field_out, options, datetime_format);
			}
			if (found && is_list) {
				CompatFlatValidity(field_out).SetValid(row);
				CompatFlatData<list_entry_t>(field_out)[row] =
				    list_entry_t(list_start, ListVector::GetListSize(field_out) - list_start);
			}
		}

		if (!found) {
			FlatVector::SetNull(field_out, row, true);
		}
	}
}

void XMLSchemaInference::WriteListFromNode(xmlNodePtr node, const LogicalType &list_type, Vector &out, idx_t row,
                                           const XMLSchemaOptions &options, const std::string &datetime_format) {
	auto &element_type = ListType::GetChildType(list_type);
	const idx_t list_start = ListVector::GetListSize(out);
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			AppendListItem(child, element_type, out, options, datetime_format);
		}
	}
	CompatFlatValidity(out).SetValid(row);
	CompatFlatData<list_entry_t>(out)[row] = list_entry_t(list_start, ListVector::GetListSize(out) - list_start);
}

void XMLSchemaInference::AppendListItem(xmlNodePtr node, const LogicalType &element_type, Vector &list,
                                        const XMLSchemaOptions &options, const std::string &datetime_format) {
	const idx_t size = ListVector::GetListSize(list);
	ListVector::Reserve(list, size + 1);
	WriteNodeValue(node, element_type, CompatListGetChild(list), size, options, datetime_format);
	ListVector::SetListSize(list, size + 1);
}

// Writes the LIST of every child of record named name, or NULL when there is none.
void XMLSchemaInference::WriteChildList(xmlNodePtr record, const std::string &name, const LogicalType &list_type,
                                        Vector &out, idx_t row, const XMLSchemaOptions &options,
                                        const std::string &datetime_format) {
	const idx_t list_start = ListVector::GetListSize(out);
	for (xmlNodePtr child = record->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE && xmlStrcmp(child->name, (const xmlChar *)name.c_str()) == 0) {
			AppendListItems(child, ListType::GetChildType(list_type), out, options, datetime_format);
		}
	}
	const idx_t length = ListVector::GetListSize(out) - list_start;
	if (length == 0) {
		FlatVector::SetNull(out, row, true);
		return;
	}
	CompatFlatValidity(out).SetValid(row);
	CompatFlatData<list_entry_t>(out)[row] = list_entry_t(list_start, length);
}

// Append the items one occurrence of a repeated element contributes to a LIST. Usually that is one
// item, the occurrence's own value. An occurrence that only wraps child elements
// (<l><i>1</i><i>2</i></l>) holds its items as those children instead, and reading it as a single
// typed scalar would concatenate their text into '12'. A VARCHAR list keeps such an occurrence as
// one serialized fragment, which is lossless, and STRUCT or LIST items extract their own children.
void XMLSchemaInference::AppendListItems(xmlNodePtr node, const LogicalType &element_type, Vector &list,
                                         const XMLSchemaOptions &options, const std::string &datetime_format) {
	const bool scalar_item = element_type.id() != LogicalTypeId::VARCHAR &&
	                         element_type.id() != LogicalTypeId::STRUCT && element_type.id() != LogicalTypeId::LIST;
	if (scalar_item && !HasDirectText(node)) {
		bool wrapped = false;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type == XML_ELEMENT_NODE) {
				AppendListItem(child, element_type, list, options, datetime_format);
				wrapped = true;
			}
		}
		if (wrapped) {
			return;
		}
	}
	AppendListItem(node, element_type, list, options, datetime_format);
}

Value XMLSchemaInference::ExtractXMLArrayFromNode(xmlNodePtr node) {
	if (!node) {
		return Value(); // NULL value
	}

	vector<Value> xml_values;
	xmlNodePtr child = node->children;

	while (child) {
		if (child->type == XML_ELEMENT_NODE) {
			// Each child element becomes a well-formed XML string
			xmlBufferPtr buffer = xmlBufferCreate();
			if (buffer) {
				xmlNodeDump(buffer, child->doc, child, 0, 1);

				// RAII: Copy the content before freeing the buffer
				const xmlChar *content = xmlBufferContent(buffer);
				if (content) {
					std::string xml_string((const char *)content);
					// Create XML-typed value
					Value xml_value(xml_string);
					xml_values.push_back(xml_value);
				}
				xmlBufferFree(buffer);
			}
		}
		child = child->next;
	}

	// Return as LIST<XML>
	return Value::LIST(XMLTypes::XMLType(), xml_values);
}

} // namespace duckdb
