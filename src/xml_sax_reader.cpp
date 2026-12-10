#include "xml_sax_reader.hpp"
#include "xml_utils.hpp"
#include "xml_file_io.hpp"
#include "duckdb_compat.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include <libxml/SAX2.h>
#include <cctype>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {

// libxml2's tree builder takes the parser context as its callback argument, so the stream state
// rides on the context's _private slot.
static XMLRecordStream::State &StreamState(void *ctx) {
	return *static_cast<XMLRecordStream::State *>(static_cast<xmlParserCtxtPtr>(ctx)->_private);
}

// Compare an element name as read_xml resolves it: prefixed in namespaces := 'keep', local otherwise.
static bool NameEquals(const std::string &name, const xmlChar *localname, const xmlChar *prefix, bool keep_prefix) {
	auto local = reinterpret_cast<const char *>(localname);
	if (keep_prefix && prefix) {
		auto pre = reinterpret_cast<const char *>(prefix);
		auto pre_len = strlen(pre);
		return name.size() > pre_len && name.compare(0, pre_len, pre) == 0 && name[pre_len] == ':' &&
		       name.compare(pre_len + 1, std::string::npos, local) == 0;
	}
	return name == local;
}

// root_element: the local name, or prefix:name to match the prefix as well (issue #323; DOM does the same).
static bool RootNameMatches(const std::string &name, const xmlChar *localname, const xmlChar *prefix) {
	auto local = reinterpret_cast<const char *>(localname);
	auto colon = name.find(':');
	if (colon == std::string::npos) {
		return name == local;
	}
	return prefix && name.compare(0, colon, reinterpret_cast<const char *>(prefix)) == 0 &&
	       name.compare(colon + 1, std::string::npos, local) == 0;
}

// Reads xsi:nil from the built element as ApplyXsiNil does, with entities expanded and DTD defaults left out.
static bool IsXsiNilElement(xmlNodePtr node) {
	xmlAttrPtr nil_attr = xmlHasNsProp(node, BAD_CAST "nil", BAD_CAST XMLSchemaInference::XSI_NAMESPACE_URI);
	if (!nil_attr || nil_attr->type != XML_ATTRIBUTE_NODE) {
		return false;
	}
	xmlChar *value = xmlNodeGetContent(reinterpret_cast<xmlNodePtr>(nil_attr));
	bool is_nil = XMLSchemaInference::IsXsiNilTrue(reinterpret_cast<const char *>(value));
	xmlFree(value);
	return is_nil;
}

static bool IsRecordStart(const XMLRecordStream::State &s, const xmlChar *localname, const xmlChar *prefix) {
	if (s.root_is_record) {
		return s.depth == 1;
	}
	if (s.use_record_path) {
		return s.record_path.Matches(s.open_names);
	}
	if (!s.record_tag.empty()) {
		return NameEquals(s.record_tag, localname, prefix, s.keep_prefix);
	}
	if (!s.root_element.empty()) {
		return s.root_depth > 0 && !s.root_done && s.depth == s.root_depth + 1;
	}
	return s.depth == 2;
}

// libxml2 parses an entity's content once through these callbacks into a list it keeps as the entity's children, so
// that content is built in full and never selected or freed as records.
static bool InEntity(void *ctx) {
	return static_cast<xmlParserCtxtPtr>(ctx)->inputNr > 1;
}

static void StreamStartElement(void *ctx, const xmlChar *localname, const xmlChar *prefix, const xmlChar *URI,
                               int nb_namespaces, const xmlChar **namespaces, int nb_attributes, int nb_defaulted,
                               const xmlChar **attributes) {
	auto &s = StreamState(ctx);
	if (s.stopped) {
		return;
	}
	if (InEntity(ctx)) {
		xmlSAX2StartElementNs(ctx, localname, prefix, URI, nb_namespaces, namespaces, nb_attributes, nb_defaulted,
		                      attributes);
		return;
	}
	s.depth++;
	s.holds_record.push_back(false);
	if (s.depth == 1) {
		auto local = reinterpret_cast<const char *>(localname);
		s.root_name = prefix ? std::string(reinterpret_cast<const char *>(prefix)) + ":" + local : local;
		if (!prefix && URI) {
			s.root_default_namespace = reinterpret_cast<const char *>(URI);
		}
	}
	if (s.use_record_path) {
		s.open_names.emplace_back(reinterpret_cast<const char *>(localname));
	}
	if (s.record_depth == 0 && s.nil_depth == 0) {
		if (IsRecordStart(s, localname, prefix)) {
			s.record_depth = s.depth;
			// The start tag was still buffered when the last chunk ended, so it begins after what was consumed then
			s.record_start_bytes = s.consumed_bytes;
			s.record_entity_bytes = 0;
			if (s.keep_records && !s.sample_started) {
				s.sample_started = true;
				s.sample_start_bytes = s.consumed_bytes;
			}
			std::fill(s.holds_record.begin(), s.holds_record.end(), true);
		} else if (!s.root_element.empty() && s.root_depth == 0 && RootNameMatches(s.root_element, localname, prefix)) {
			s.root_depth = s.depth;
		}
	}
	xmlSAX2StartElementNs(ctx, localname, prefix, URI, nb_namespaces, namespaces, nb_attributes, nb_defaulted,
	                      attributes);
	auto node = static_cast<xmlParserCtxtPtr>(ctx)->node;
	if (s.record_depth == 0 && s.nil_depth == 0 && node && IsXsiNilElement(node)) {
		s.nil_depth = s.depth;
	}
}

static bool IsBlankText(xmlNodePtr node) {
	if (node->type != XML_TEXT_NODE || !node->content) {
		return false;
	}
	for (const xmlChar *c = node->content; *c; c++) {
		if (!std::isspace(*c)) {
			return false;
		}
	}
	return true;
}

// Frees indentation between child elements in a kept inference sample, which inference never reads.
// Mixed content keeps its whitespace.
static void DropFormattingText(xmlNodePtr node) {
	bool has_element = false;
	for (xmlNodePtr child = node->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			has_element = true;
		} else if ((child->type == XML_TEXT_NODE || child->type == XML_CDATA_SECTION_NODE) && !IsBlankText(child)) {
			return;
		}
	}
	if (!has_element) {
		return;
	}
	xmlNodePtr child = node->children;
	while (child) {
		xmlNodePtr next = child->next;
		if (IsBlankText(child)) {
			xmlUnlinkNode(child);
			xmlFreeNode(child);
		}
		child = next;
	}
}

static void StreamEndElement(void *ctx, const xmlChar *localname, const xmlChar *prefix, const xmlChar *URI) {
	auto &s = StreamState(ctx);
	if (s.stopped) {
		return;
	}
	if (InEntity(ctx)) {
		xmlSAX2EndElementNs(ctx, localname, prefix, URI);
		return;
	}
	auto parser = static_cast<xmlParserCtxtPtr>(ctx);
	xmlNodePtr node = parser->node;
	xmlSAX2EndElementNs(ctx, localname, prefix, URI);
	if (s.keep_records && s.record_depth != 0 && node) {
		DropFormattingText(node);
	}
	bool holds_record = s.holds_record.back();
	s.holds_record.pop_back();
	if (s.use_record_path) {
		s.open_names.pop_back();
	}

	if (s.record_depth == s.depth) {
		s.record_depth = 0;
		if (!s.keep_records) {
			xmlUnlinkNode(node);
		}
		XMLSchemaInference::ApplyXsiNil(node);
		s.records.push_back(node);
		s.records_completed++;
		if (s.max_records > 0 && s.records_completed >= s.max_records) {
			s.stopped = true;
			xmlStopParser(parser);
		}
	} else if (s.record_depth == 0 && node) {
		if (s.depth == s.root_depth) {
			s.root_done = true;
		}
		if (!holds_record) {
			xmlUnlinkNode(node);
			xmlFreeNode(node);
		} else if (!s.keep_records) {
			// Records unlinked from this element may still point at namespaces it declares.
			xmlUnlinkNode(node);
			s.garbage.push_back(node);
		}
	}
	if (s.nil_depth == s.depth) {
		s.nil_depth = 0;
	}
	s.depth--;
}

// Content outside a record is never read, so it is never built, except an entity's content.
static bool InRecord(void *ctx) {
	auto &s = StreamState(ctx);
	return !s.stopped && (s.record_depth > 0 || InEntity(ctx));
}

static void StreamCharacters(void *ctx, const xmlChar *ch, int len) {
	if (InRecord(ctx)) {
		xmlSAX2Characters(ctx, ch, len);
	}
}

static void StreamCdataBlock(void *ctx, const xmlChar *value, int len) {
	if (InRecord(ctx)) {
		xmlSAX2CDataBlock(ctx, value, len);
	}
}

static void StreamComment(void *ctx, const xmlChar *value) {
	if (InRecord(ctx)) {
		xmlSAX2Comment(ctx, value);
	}
}

static void StreamProcessingInstruction(void *ctx, const xmlChar *target, const xmlChar *data) {
	if (InRecord(ctx)) {
		xmlSAX2ProcessingInstruction(ctx, target, data);
	}
}

static void StreamReference(void *ctx, const xmlChar *name) {
	if (!InRecord(ctx)) {
		return;
	}
	xmlSAX2Reference(ctx, name);
	auto &s = StreamState(ctx);
	if (InEntity(ctx) || s.max_record_bytes == 0) {
		return;
	}
	auto parser = static_cast<xmlParserCtxtPtr>(ctx);
	xmlEntityPtr entity = xmlGetDocEntity(parser->myDoc, name);
	if (!entity) {
		return;
	}
	idx_t size = entity->expandedSize > 0 ? entity->expandedSize : static_cast<idx_t>(MaxValue(entity->length, 0));
	s.record_entity_bytes += size;
	if (s.keep_records) {
		s.sample_entity_bytes += size;
	}
	// A record of many references can complete within one chunk, before ParseChunk checks it, so check here and let
	// ParseChunk raise: an exception must not cross libxml2's frames.
	if (s.fed_bytes - s.record_start_bytes + s.record_entity_bytes > s.max_record_bytes) {
		s.record_too_large = true;
		s.stopped = true;
		xmlStopParser(parser);
	}
}

XMLRecordStream::XMLRecordStream(std::unique_ptr<FileHandle> file_p, const std::string &filename_p,
                                 const XMLSchemaOptions &options, idx_t max_records, bool keep_records,
                                 std::string prefix_p)
    : filename(filename_p), file(std::move(file_p)), unread(std::move(prefix_p)) {
	std::string tag = options.record_element;
	if (tag.size() >= 2 && tag[0] == '/' && tag[1] == '/') {
		tag = tag.substr(2);
	}
	if (ParseRecordPath(options.record_element, state.record_path)) {
		state.use_record_path = true;
	} else if (tag.find_first_of("/@*[]") != std::string::npos) {
		throw InvalidInputException("SAX reader: record_element '%s' contains XPath syntax not supported in SAX mode. "
		                            "Use an element name (e.g., 'item'), a path of element names (e.g., 'root/item'), "
		                            "or set streaming:=false.",
		                            options.record_element);
	}
	state.record_tag = tag;
	state.root_element = options.root_element;
	state.root_is_record = options.max_depth == 0;
	state.keep_prefix = options.namespaces == "keep";
	state.keep_records = keep_records;
	state.max_records = max_records;
	state.max_record_bytes = options.max_record_bytes;

	memset(&handler, 0, sizeof(handler));
	xmlSAXVersion(&handler, 2);
	handler.startElementNs = StreamStartElement;
	handler.endElementNs = StreamEndElement;
	handler.characters = StreamCharacters;
	handler.ignorableWhitespace = StreamCharacters;
	handler.cdataBlock = StreamCdataBlock;
	handler.comment = StreamComment;
	handler.processingInstruction = StreamProcessingInstruction;
	handler.reference = StreamReference;

	XMLUtils::EnsureSecureParsing();
	ctxt = xmlCreatePushParserCtxt(&handler, nullptr, nullptr, 0, filename.c_str());
	if (!ctxt) {
		throw IOException("Could not create SAX push parser context for '%s'", filename);
	}
	ctxt->_private = &state;
	// XML_PARSE_HUGE lifts libxml2's default limits on text-node size and depth, which a large
	// streamed file would exceed.
	xmlCtxtUseOptions(ctxt, XML_PARSE_NOWARNING | XML_PARSE_NONET | XML_PARSE_HUGE);
	// Errors go to this handler rather than stderr.
	xmlCtxtSetErrorHandler(ctxt, XMLCaptureFirstError, &failure);
}

XMLRecordStream::~XMLRecordStream() {
	if (prefetched.valid()) {
		prefetched.wait();
	}
	ReleaseRecords();
	if (ctxt) {
		if (ctxt->myDoc) {
			xmlFreeDoc(ctxt->myDoc);
			ctxt->myDoc = nullptr;
		}
		xmlFreeParserCtxt(ctxt);
	}
}

void XMLRecordStream::StartPrefetch() {
	auto read_size = next_read_size;
	next_read_size = MinValue<idx_t>(read_size * 2, MAX_READ_SIZE);
	if (prefetch_buffer.capacity() > MAX_READ_SIZE) {
		std::string().swap(prefetch_buffer);
	}
	prefetch_buffer.clear();
	prefetch_buffer.reserve(MAX_READ_SIZE);
	prefetch_buffer.resize(read_size);
	auto handle = file.get();
	auto dest = &prefetch_buffer[0];
	try {
		prefetched =
		    std::async(std::launch::async, [handle, dest, read_size]() { return handle->Read(dest, read_size); });
	} catch (const std::system_error &) {
		// No thread to read on: read synchronously from here on
		prefetch = false;
		next_read_size = read_size;
	}
}

bool XMLRecordStream::ParseChunk() {
	if (finished) {
		return false;
	}
	if (unread_offset == unread.size() && prefetched.valid()) {
		auto got = prefetched.get();
		if (got < 0) {
			throw IOException("Could not read from file \"%s\"", filename);
		}
		std::swap(unread, prefetch_buffer);
		unread.resize(UnsafeNumericCast<idx_t>(got));
		unread_offset = 0;
		if (got > 0) {
			StartPrefetch();
		}
	} else if (unread_offset == unread.size()) {
		auto read_size = next_read_size;
		next_read_size = MinValue<idx_t>(read_size * 2, MAX_READ_SIZE);
		// A non-seekable input's prefix can be larger than the largest read. Free it once the parser has it.
		if (unread.capacity() > MAX_READ_SIZE) {
			std::string().swap(unread);
		}
		// Reserve the largest read once, so the buffer does not move as reads grow. Its pages fill only as reads do.
		unread.clear();
		unread.reserve(MAX_READ_SIZE);
		unread.resize(read_size);
		auto got = file->Read(&unread[0], read_size);
		if (got < 0) {
			throw IOException("Could not read from file \"%s\"", filename);
		}
		unread.resize(UnsafeNumericCast<idx_t>(got));
		unread_offset = 0;
		if (prefetch && got > 0) {
			StartPrefetch();
		}
	}
	const char *data = unread.data() + unread_offset;
	idx_t bytes_read = MinValue<idx_t>(unread.size() - unread_offset, CHUNK_SIZE);
	unread_offset += bytes_read;
	bool terminate = bytes_read == 0;
	int result = xmlParseChunk(ctxt, terminate ? nullptr : data, static_cast<int>(bytes_read), terminate);
	state.fed_bytes += bytes_read;
	auto consumed = xmlByteConsumed(ctxt);
	state.consumed_bytes = consumed > 0 ? MinValue<idx_t>(NumericCast<idx_t>(consumed), state.fed_bytes) : 0;
	CheckMemory();
	// Reaching max_records stops the parse mid-document, which libxml2 reports as an error.
	if (state.stopped) {
		finished = true;
		std::string().swap(unread);
		return false;
	}
	if (result != 0) {
		ThrowParseError();
	}
	finished = terminate;
	if (finished) {
		std::string().swap(unread);
	}
	if (finished && !state.root_element.empty() && state.root_depth == 0 && state.record_tag.empty() &&
	    !state.use_record_path && !state.root_is_record) {
		throw InvalidInputException("root_element '%s' matched no element in \"%s\".", state.root_element, filename);
	}
	return !finished;
}

// libxml2 builds the tree outside the buffer manager, so the input bytes behind what the stream holds stay under
// max_record_bytes: bytes buffered but not yet parsed (a start tag, comment or PI is buffered whole before its
// callback), the open record with its entity references expanded, and a kept inference sample.
void XMLRecordStream::CheckMemory() {
	auto limit = state.max_record_bytes;
	if (limit == 0) {
		return;
	}
	auto limit_text = StringUtil::BytesToHumanReadableString(limit);
	if (state.fed_bytes - state.consumed_bytes > limit) {
		throw OutOfMemoryException("Reading '%s' buffers more than %s of input for one element, a quarter of "
		                           "memory_limit. Raise memory_limit to read it.",
		                           filename, limit_text);
	}
	if (state.record_too_large ||
	    (state.record_depth != 0 && state.fed_bytes - state.record_start_bytes + state.record_entity_bytes > limit)) {
		throw OutOfMemoryException("A record in '%s' spans more than %s of input, a quarter of memory_limit. Raise "
		                           "memory_limit to read it.",
		                           filename, limit_text);
	}
	if (state.keep_records && state.records_completed > 0 && !state.stopped &&
	    state.fed_bytes - state.sample_start_bytes + state.sample_entity_bytes > limit) {
		// The sample is full: end it at the last complete record, dropping the one in progress
		if (state.record_depth != 0) {
			xmlNodePtr record = ctxt->node;
			for (int d = state.depth; record && d > state.record_depth; d--) {
				record = record->parent;
			}
			if (record) {
				xmlUnlinkNode(record);
				state.garbage.push_back(record);
			}
		}
		state.stopped = true;
		xmlStopParser(ctxt);
	}
}

void XMLRecordStream::ReleaseRecords() {
	if (!state.keep_records) {
		for (auto node : state.records) {
			xmlFreeNode(node);
		}
	}
	state.records.clear();
	for (auto node : state.garbage) {
		xmlFreeNode(node);
	}
	state.garbage.clear();
}

xmlDocPtr XMLRecordStream::TakeDocument() {
	xmlDocPtr doc = ctxt->myDoc;
	ctxt->myDoc = nullptr;
	return doc;
}

// libxml2 stops the SAX callbacks at a fatal error, so the record state still describes where it happened.
void XMLRecordStream::ThrowParseError() {
	failure.CaptureLastError(ctxt);
	// A seekable file's size is known before the parse ends. A pipe's is not.
	if (file && file->CanSeek()) {
		failure.input_size = file->GetFileSize();
	}
	if (state.record_depth == 0) {
		ThrowXMLParseError(filename, failure);
	}
	std::string tag = state.root_is_record ? std::string() : state.record_tag;
	if (tag.empty() && StringUtil::StartsWith(failure.element_path, "/") &&
	    !StringUtil::StartsWith(failure.element_path, "//")) {
		auto names = StringUtil::Split(failure.element_path.substr(1), '/');
		if (idx_t(state.record_depth) <= names.size()) {
			tag = names[state.record_depth - 1];
		}
	}
	ThrowXMLParseError(filename, failure, optional_idx(state.records_completed + 1), tag);
}

std::vector<XMLColumnInfo> SAXStreamReader::InferSchemaFromStream(FileSystem &fs, const std::string &filename,
                                                                  const XMLSchemaOptions &options,
                                                                  RecordMatchReport *report) {
	idx_t sample_count = static_cast<idx_t>(options.sample_size > 0 ? options.sample_size : 50);
	XMLDocRAII doc;
	{
		XMLRecordStream stream(OpenXMLFile(fs, filename, options.compression), filename, options, sample_count, true);
		while (stream.ParseChunk()) {
		}
		if (report) {
			report->matched = !stream.Records().empty();
			report->root_name = stream.RootName();
			report->root_default_namespace = stream.RootDefaultNamespace();
		}
		if (stream.Records().empty()) {
			return {};
		}
		doc = XMLDocRAII(stream.TakeDocument());
	}

	auto columns = XMLSchemaInference::InferSchemaFromDocument(doc, options);

	if (options.sample_size <= 0) {
		WidenSchemaForOutOfSampleValues(fs, filename, options, columns);
	}
	return columns;
}

std::vector<XMLColumnInfo> SAXStreamReader::InferSchemaFullPass(FileSystem &fs, const std::string &filename,
                                                                const XMLSchemaOptions &options,
                                                                RecordMatchReport *report) {
	XMLShapeAccumulator accumulator(options);
	XMLRecordStream stream(OpenXMLFile(fs, filename, options.compression), filename, options);
	stream.PrefetchReads();
	bool more = true;
	while (more) {
		more = stream.ParseChunk();
		// The stream applied ApplyXsiNil to each record, as DOM inference does to the document
		for (auto record : stream.Records()) {
			accumulator.AddRecord(record);
		}
		stream.ReleaseRecords();
	}
	if (report) {
		report->matched = accumulator.RecordCount() > 0;
		report->root_name = stream.RootName();
		report->root_default_namespace = stream.RootDefaultNamespace();
	}
	return accumulator.Finish();
}

static bool IsNullString(const std::string &text, const XMLSchemaOptions &options) {
	for (const auto &ns : options.null_strings) {
		if (text == ns) {
			return true;
		}
	}
	return false;
}

// True for the scalar types ConvertToValue can REJECT (i.e. that XmlUncastableValue guards). VARCHAR
// accepts anything; BOOLEAN maps unknowns to NULL without erroring; STRUCT/LIST/MAP/ARRAY take a
// different extraction path. Only these can need widening.
//
// BOOLEAN is not widened: an unreadable value in a BOOLEAN column is an error, or NULL under
// ignore_errors, as on the DOM path, rather than turning the column VARCHAR.
static bool IsWidenableScalar(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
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
}

// True for a column the sample saw only empty elements for (SQLNULL, or a list of it). Any content
// outside the sample is new evidence, so it widens to VARCHAR, the type such a column had before
// SQLNULL deferred the decision to the multi-file merge.
static bool IsUnknownType(const LogicalType &type) {
	if (type.id() == LogicalTypeId::LIST) {
		return IsUnknownType(ListType::GetChildType(type));
	}
	return type.id() == LogicalTypeId::SQLNULL;
}

static LogicalType WidenUnknownToVarchar(const LogicalType &type) {
	if (type.id() == LogicalTypeId::LIST) {
		return LogicalType::LIST(WidenUnknownToVarchar(ListType::GetChildType(type)));
	}
	return LogicalType::VARCHAR;
}

static bool IsStructuredField(xmlNodePtr field, const XMLSchemaOptions &options) {
	if (field->properties && options.attr_mode != "discard") {
		return true;
	}
	for (xmlNodePtr child = field->children; child; child = child->next) {
		if (child->type == XML_ELEMENT_NODE) {
			return true;
		}
	}
	return false;
}

static std::string FieldText(xmlNodePtr field, const XMLSchemaOptions &options) {
	std::string text;
	xmlChar *content = xmlNodeGetContent(field);
	if (content) {
		text =
		    XMLSchemaInference::CleanTextContent(reinterpret_cast<const char *>(content), options.preserve_whitespace);
		xmlFree(content);
	}
	return text;
}

// Widen each scalar leaf of a STRUCT or LIST type to VARCHAR when this node's value for it does not
// cast, as DOM inference over every record would type it (issue #224). A LIST leaf is one element
// occurrence, so its node is the element itself. Struct fields match child elements by name, without
// case, as WriteStructFromNode reads them. Nested
// leaves carry no datetime format. Returns true when the type changed.
static bool WidenNestedLeaves(LogicalType &type, xmlNodePtr node, const XMLSchemaOptions &options,
                              const XMLSchemaOptions &verify_opts) {
	switch (type.id()) {
	case LogicalTypeId::LIST: {
		auto child = ListType::GetChildType(type);
		if (!WidenNestedLeaves(child, node, options, verify_opts)) {
			return false;
		}
		type = LogicalType::LIST(child);
		return true;
	}
	case LogicalTypeId::STRUCT: {
		auto children = StructType::GetChildTypes(type);
		bool changed = false;
		for (xmlNodePtr child = node->children; child; child = child->next) {
			if (child->type != XML_ELEMENT_NODE) {
				continue;
			}
			for (auto &entry : children) {
				if (xmlStrcasecmp(child->name, (const xmlChar *)CompatIdentifierName(entry.first).c_str()) == 0) {
					changed = WidenNestedLeaves(entry.second, child, options, verify_opts) || changed;
					break;
				}
			}
		}
		if (!changed) {
			return false;
		}
		type = LogicalType::STRUCT(std::move(children));
		return true;
	}
	default: {
		if (!IsWidenableScalar(type) || IsStructuredField(node, options)) {
			return false;
		}
		auto text = FieldText(node, options);
		if (text.empty() || IsNullString(text, options)) {
			return false;
		}
		if (!XMLSchemaInference::ConvertToValuePublic(text, type, verify_opts, "").IsNull()) {
			return false;
		}
		type = LogicalType::VARCHAR;
		return true;
	}
	}
}

void SAXStreamReader::WidenSchemaForOutOfSampleValues(FileSystem &fs, const std::string &filename,
                                                      const XMLSchemaOptions &options,
                                                      std::vector<XMLColumnInfo> &columns) {
	std::vector<bool> widen(columns.size(), false);

	// A child element first seen past the sample window is missing from the schema, so querying it
	// would be a bind error. This pass already streams every record, so it also discovers those
	// fields and appends them. Late attributes are out of scope: their naming depends on attr_mode.
	std::unordered_set<std::string> known;
	known.reserve(columns.size() * 2);
	std::unordered_map<std::string, idx_t> element_columns;
	for (idx_t i = 0; i < columns.size(); i++) {
		known.insert(columns[i].name);
		if (!columns[i].is_attribute) {
			element_columns.emplace(columns[i].name, i);
		}
	}
	std::vector<std::string> discovered;

	// ignore_errors so ConvertToValuePublic returns a typed NULL on an uncastable value instead of
	// throwing; combined with the empty/nullstr pre-filter below, a NULL result means "cast failed".
	XMLSchemaOptions verify_opts = options;
	verify_opts.ignore_errors = true;

	auto test_field = [&](xmlNodePtr field, idx_t i) {
		auto &type = columns[i].type;
		bool unknown = IsUnknownType(type);
		if (!unknown && (type.id() == LogicalTypeId::STRUCT || type.id() == LogicalTypeId::LIST)) {
			WidenNestedLeaves(type, field, options, verify_opts);
			return;
		}
		if (!unknown && !IsWidenableScalar(type)) {
			return;
		}
		if (IsStructuredField(field, options)) {
			widen[i] = unknown;
			return;
		}
		auto text = FieldText(field, options);
		if (text.empty() || IsNullString(text, options)) {
			return;
		}
		if (unknown) {
			widen[i] = true;
			return;
		}
		Value v = XMLSchemaInference::ConvertToValuePublic(text, type, verify_opts, columns[i].winning_datetime_format);
		widen[i] = v.IsNull();
	};

	XMLRecordStream stream(OpenXMLFile(fs, filename, options.compression), filename, options);
	bool more;
	do {
		more = stream.ParseChunk();
		for (auto record : stream.Records()) {
			for (xmlNodePtr field = record->children; field; field = field->next) {
				if (field->type != XML_ELEMENT_NODE) {
					continue;
				}
				std::string name(reinterpret_cast<const char *>(field->name));
				if (known.insert(name).second) {
					discovered.push_back(name);
					continue;
				}
				auto it = element_columns.find(name);
				if (it != element_columns.end() && !widen[it->second]) {
					test_field(field, it->second);
				}
			}
		}
		stream.ReleaseRecords();
	} while (more);

	for (idx_t i = 0; i < columns.size(); i++) {
		if (widen[i]) {
			columns[i].type =
			    IsUnknownType(columns[i].type) ? WidenUnknownToVarchar(columns[i].type) : LogicalType::VARCHAR;
			columns[i].winning_datetime_format.clear();
		}
	}

	// A column first seen past the sample has no inferred type to widen from, so it is VARCHAR.
	// `columns :=` overrides it.
	for (const auto &name : discovered) {
		columns.emplace_back(name, LogicalType::VARCHAR);
	}
}

} // namespace duckdb
