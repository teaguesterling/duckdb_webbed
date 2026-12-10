#include "xml_parse_error.hpp"

#include <cstdarg>
#include <cstdio>

namespace duckdb {

static constexpr int MAX_ELEMENT_PATH_DEPTH = 32;
// The streamed reader sets XML_PARSE_HUGE, so one name can be megabytes long (issue #295).
static constexpr size_t MAX_ELEMENT_NAME_BYTES = 256;

XMLParseFailure::~XMLParseFailure() {
	xmlResetError(&error);
}

void XMLParseFailure::CaptureLastError(xmlParserCtxtPtr ctxt) {
	if (captured || !ctxt) {
		return;
	}
	const xmlError *last = xmlCtxtGetLastError(ctxt);
	if (last && last->code != XML_ERR_OK && xmlCopyError(last, &error) == 0) {
		captured = true;
	}
}

static void AppendFormatted(void *data, const char *msg, ...) {
	auto &out = *static_cast<std::string *>(data);
	va_list args;
	va_start(args, msg);
	va_list measure;
	va_copy(measure, args);
	int size = vsnprintf(nullptr, 0, msg, measure);
	va_end(measure);
	// libxml2 calls this from C, so an allocation failure must not unwind through it.
	try {
		if (size > 0) {
			auto start = out.size();
			out.resize(start + static_cast<size_t>(size) + 1);
			vsnprintf(&out[start], static_cast<size_t>(size) + 1, msg, args);
			out.resize(start + static_cast<size_t>(size));
		}
	} catch (...) {
	}
	va_end(args);
}

// libxml2 marks the name stack deprecated but doesn't offer an accessor for it. It is the stack the parser reports in
// its own "Premature end of data" errors.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
static void AppendElementName(std::string &path, const char *name) {
	size_t len = 0;
	while (len <= MAX_ELEMENT_NAME_BYTES && name[len]) {
		len++;
	}
	if (len <= MAX_ELEMENT_NAME_BYTES) {
		path.append(name, len);
		return;
	}
	// Back up over UTF-8 continuation bytes so the cut does not split a character.
	size_t cut = MAX_ELEMENT_NAME_BYTES;
	while (cut > 0 && (static_cast<unsigned char>(name[cut]) & 0xC0) == 0x80) {
		cut--;
	}
	path.append(name, cut);
	path += "...";
}

static std::string OpenElementPath(xmlParserCtxtPtr ctxt) {
	if (!ctxt || !ctxt->nameTab || ctxt->nameNr <= 0) {
		return std::string();
	}
	int first = ctxt->nameNr > MAX_ELEMENT_PATH_DEPTH ? ctxt->nameNr - MAX_ELEMENT_PATH_DEPTH : 0;
	// A truncated path keeps the innermost elements and stays a valid XPath.
	std::string path = first > 0 ? "/" : "";
	for (int i = first; i < ctxt->nameNr; i++) {
		path += "/";
		AppendElementName(path, reinterpret_cast<const char *>(ctxt->nameTab[i]));
	}
	return path;
}
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

void XMLCaptureFirstError(void *data, const xmlError *error) {
	auto failure = static_cast<XMLParseFailure *>(data);
	if (!failure || !error || failure->captured || error->level != XML_ERR_FATAL) {
		return;
	}
	try {
		if (xmlCopyError(error, &failure->error) != 0) {
			return;
		}
		// The report reads the parser's current input, which the parse moves past. Format it here.
		xmlFormatError(error, AppendFormatted, &failure->report);
		failure->element_path = OpenElementPath(static_cast<xmlParserCtxtPtr>(error->ctxt));
		failure->captured = true;
	} catch (...) {
		// An allocation failure loses the detail, and ThrowXMLParseError reports the failure without it.
	}
}

static std::string TrimTrailingNewlines(std::string text) {
	while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
		text.pop_back();
	}
	return text;
}

void ThrowLibxmlOutOfMemory(const std::string &file_path) {
	if (file_path.empty()) {
		throw OutOfMemoryException("Failed to parse XML input: libxml2 could not allocate memory (the system may be "
		                           "under memory pressure)");
	}
	throw OutOfMemoryException(
	    "Failed to parse file \"%s\": libxml2 could not allocate memory (the system may be under memory pressure)",
	    file_path);
}

void ThrowXMLParseError(const std::string &file, const XMLParseFailure &failure, optional_idx record,
                        const std::string &record_tag) {
	if (failure.captured && failure.error.code == XML_ERR_NO_MEMORY) {
		ThrowLibxmlOutOfMemory(file);
	}
	unordered_map<string, string> extra_info;
	std::string message = file.empty() ? "Invalid XML input" : "Invalid XML in '" + file + "'";
	if (!file.empty()) {
		extra_info["file"] = file;
	}
	const auto &error = failure.error;
	if (failure.captured && error.line > 0) {
		message += " at line " + std::to_string(error.line);
		extra_info["line"] = std::to_string(error.line);
		if (error.int2 > 0) {
			message += ", column " + std::to_string(error.int2);
			extra_info["column"] = std::to_string(error.int2);
		}
	}
	if (record.IsValid()) {
		message += ", in record " + std::to_string(record.GetIndex());
		if (!record_tag.empty()) {
			message += " (<" + record_tag + ">)";
		}
		extra_info["record_index"] = std::to_string(record.GetIndex());
	}
	if (!failure.element_path.empty()) {
		message += ", at " + failure.element_path;
		extra_info["element_path"] = failure.element_path;
	}
	if (failure.captured) {
		extra_info["xml_error_code"] = std::to_string(error.code);
		auto report = TrimTrailingNewlines(failure.report);
		if (report.empty() && error.message) {
			report = TrimTrailingNewlines(error.message);
		}
		if (!report.empty()) {
			message += "\n" + report;
		}
	}
	if (failure.input_size.IsValid()) {
		auto size = std::to_string(failure.input_size.GetIndex());
		message += (file.empty() ? "\nThe input has " : "\nThe file has ") + size + " bytes.";
		extra_info["input_size"] = size;
	}
	message += file.empty() ? "\nPass ignore_errors := true to skip input that fails to parse."
	                        : "\nPass ignore_errors := true to skip files that fail to parse.";
	throw InvalidInputException(extra_info, message);
}

} // namespace duckdb
