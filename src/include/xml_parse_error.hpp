#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional_idx.hpp"
#include <libxml/parser.h>
#include <libxml/xmlerror.h>
#include <string>

namespace duckdb {

// The first fatal error of one parse, recorded by the context's error handler.
struct XMLParseFailure {
	XMLParseFailure() = default;
	~XMLParseFailure();
	XMLParseFailure(const XMLParseFailure &) = delete;
	XMLParseFailure &operator=(const XMLParseFailure &) = delete;

	// A copy of libxml2's record, owned here and released with xmlResetError.
	xmlError error {};
	// xmllint's report for the error: location, message, the source line and a caret.
	std::string report;
	// The open elements when the error was raised, as an XPath such as /root/item/name.
	std::string element_path;
	bool captured = false;
	// The size in bytes of the input, when the caller knows it: the whole content for a parse of a buffer, the file
	// size for a parse of a seekable handle. The parse may stop before the end. The error reports the size, so input
	// that was cut short shows as a smaller size than the user expects (#285).
	optional_idx input_size;

	// Record the context's last error when the handler didn't see a fatal one, such as an argument error.
	void CaptureLastError(xmlParserCtxtPtr ctxt);
};

// An xmlStructuredErrorFunc for xmlCtxtSetErrorHandler with an XMLParseFailure as its data. It records the first
// XML_ERR_FATAL error and never throws.
void XMLCaptureFirstError(void *failure, const xmlError *error);

// Throw OutOfMemoryException for a parse libxml2 could not allocate memory for. Callers throw it regardless of
// ignore_errors, since running out of memory says nothing about the input. An empty file_path means string input.
[[noreturn]] void ThrowLibxmlOutOfMemory(const std::string &file_path);

// Throw InvalidInputException for a failed parse, or OutOfMemoryException when libxml2 ran out of memory. An empty file
// means string input. record is the 1-based record the error fell in, known only to the SAX reader.
[[noreturn]] void ThrowXMLParseError(const std::string &file, const XMLParseFailure &failure,
                                     optional_idx record = optional_idx(), const std::string &record_tag = "");

} // namespace duckdb
