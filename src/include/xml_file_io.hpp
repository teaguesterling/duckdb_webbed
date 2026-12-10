#pragma once

#include "duckdb/common/file_system.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/types/value.hpp"
#include "xml_utils.hpp"

#include <functional>

namespace duckdb {

// A parsed DOM peaks at 10-14 times its file's size on real datasets and 31 times on markup of one-character
// elements, and libxml2 allocates it outside the buffer manager. Readers size their parallelism and refuse files by
// this bound.
static constexpr idx_t DOM_BYTES_PER_FILE_BYTE = 32;

// What a DOM parsed from HTML peaks at: DOM_MIN_BYTES_PER_FILE_BYTE per byte and DOM_BYTES_PER_HIGH_BYTE more for a
// byte over 0x7F, and DOM_BYTES_PER_CONVERTED_BYTE more again when the input isn't UTF-8, since converting such a byte
// can take three; DOM_BYTES_PER_NODE per open tag or text run; DOM_BYTES_PER_ATTRIBUTE per attribute;
// DOM_BYTES_PER_ATTRIBUTE_VALUE and DOM_BYTES_PER_VALUE_BYTE for its value; DOM_BYTES_PER_ID more for an id or name,
// which libxml2 keeps in a table; and DOM_BYTES_PER_CROWDED_ATTRIBUTE more past DOM_UNCROWDED_ATTRIBUTES in one tag.
// Fit to libxml2's peak on real HTML files over 200 KB and on generated markup, to stay at least 1.05 times it (#267).
static constexpr idx_t DOM_MIN_BYTES_PER_FILE_BYTE = 5;
static constexpr idx_t DOM_BYTES_PER_HIGH_BYTE = 4;
static constexpr idx_t DOM_BYTES_PER_CONVERTED_BYTE = 5;
static constexpr idx_t DOM_BYTES_PER_NODE = 246;
static constexpr idx_t DOM_BYTES_PER_ATTRIBUTE = 147;
static constexpr idx_t DOM_BYTES_PER_ATTRIBUTE_VALUE = 145;
static constexpr idx_t DOM_BYTES_PER_VALUE_BYTE = 12;
static constexpr idx_t DOM_BYTES_PER_ID = 162;
static constexpr idx_t DOM_BYTES_PER_CROWDED_ATTRIBUTE = 68;
static constexpr idx_t DOM_UNCROWDED_ATTRIBUTES = 8;

//! Estimates the memory an HTML DOM peaks at from the bytes it parses, fed in any number of chunks. A node is '<'
//! before an ASCII letter, '!' or '?', or '>' before a byte other than '<', counted anywhere. An attribute is a name
//! inside a tag, where a quoted value can hold '>', and its value is the '=' after it and the bytes that follow.
class DOMCostCounter {
public:
	//! Set when the bytes fed aren't UTF-8, so libxml2 converts them.
	bool converted = false;
	//! Names the encoding of the bytes fed, as DetectHTMLHandleEncoding does. UTF-16 is read by its 16-bit units, so
	//! a tag in it counts as one in ASCII, and every byte of a 7-bit stateful encoding (ISO-2022) counts as a high
	//! byte, since libxml2 converts each to UTF-8 bytes over 0x7F. UTF-8 is checked for byte sequences that aren't
	//! well-formed UTF-8, overlong forms and surrogates included, which libxml2 converts too.
	void SetEncoding(const std::string &name);
	void Feed(const char *data, idx_t size);
	idx_t Estimate() const {
		auto per_high_byte = DOM_BYTES_PER_HIGH_BYTE + (converted || invalid_utf8 ? DOM_BYTES_PER_CONVERTED_BYTE : 0);
		return DOM_MIN_BYTES_PER_FILE_BYTE * bytes + per_high_byte * high_bytes + DOM_BYTES_PER_NODE * nodes +
		       DOM_BYTES_PER_ATTRIBUTE * attributes + DOM_BYTES_PER_ATTRIBUTE_VALUE * values +
		       DOM_BYTES_PER_VALUE_BYTE * value_bytes + DOM_BYTES_PER_ID * ids +
		       DOM_BYTES_PER_CROWDED_ATTRIBUTE * crowded_attributes;
	}

private:
	//! Counts the bytes as one stream of 8-bit characters. `bytes` is counted by Feed.
	void FeedBytes(const char *data, idx_t size);
	idx_t bytes = 0;
	idx_t high_bytes = 0;
	idx_t nodes = 0;
	idx_t attributes = 0;
	idx_t values = 0;
	idx_t value_bytes = 0;
	idx_t ids = 0;
	idx_t crowded_attributes = 0;
	idx_t tag_attributes = 0;
	// The last attribute name, lower case, cut after 7 bytes so a longer name isn't taken for a short one
	char name[8] = {};
	idx_t name_size = 0;
	bool unquoted = false;
	char last = '\0';
	bool in_tag = false;
	char quote = '\0';
	bool after_equals = false;
	bool after_space = false;
	// 0 for UTF-8 and other 8-bit encodings, else the byte order of UTF-16, as 1 for little and 2 for big endian
	int utf16 = 0;
	bool has_half = false;
	unsigned char half = 0;
	bool all_high = false;
	bool check_utf8 = false;
	bool invalid_utf8 = false;
	int continuation = 0;
	// The range of the next continuation byte. Only the first one after some lead bytes is narrower than 80 to BF.
	unsigned char next_low = 0x80;
	unsigned char next_high = 0xBF;
};

//! How many DOMs of a `file_size`-byte file fit in memory_limit at once, at `bytes_per_file_byte`. 0 when not one
//! does. Readers cap the files they parse at once by it.
idx_t DOMsThatFit(ClientContext &context, idx_t file_size, idx_t bytes_per_file_byte = DOM_BYTES_PER_FILE_BYTE);

//! Expand each file pattern to its matches, sorted within a pattern and kept in list order across patterns, with what
//! the glob learned about each file. A pattern that matches nothing, a literal path included, raises an IOException
//! naming it, unless skip_missing is set. Then it is skipped.
vector<OpenFileInfo> GlobFilePatterns(FileSystem &fs, const vector<string> &patterns, bool skip_missing);
//! The size a glob reported for a file, when the filesystem reports one.
optional_idx GlobbedFileSize(const OpenFileInfo &file);

//! The maximum_file_size parameter in bytes. A negative value raises an InvalidInputException.
idx_t MaximumFileSizeParameter(const Value &value);

//! Open an input file. compression is the read_xml parameter, parsed here so an unknown scheme fails when a file
//! opens, as on DuckDB v2.0. "auto" decompresses a name ending in .gz, or .zst once the parquet extension is loaded.
unique_ptr<FileHandle> OpenXMLFile(FileSystem &fs, const string &path, const string &compression);

//! Read a whole file into content. Returns false when the file holds more than max_size bytes. A compressed file
//! only reveals that by decompressing up to the limit, so Reset the handle before reading it again.
bool ReadXMLFile(FileHandle &handle, idx_t max_size, string &content);

//! Whether to parse a file with ParseXMLFile. A small file reads faster whole, and only a large one's bytes are worth
//! freeing.
bool ParsesFromHandle(FileHandle &handle);

//! Parse a file into a DOM as it reads, without holding a copy of its bytes.
XMLDocRAII ParseXMLFile(FileHandle &handle, bool is_html, XMLParseFailure *failure = nullptr);

//! Called as a parse reads with how much its DOMCostCounter estimate grew. It throws to stop the parse.
using DOMReserve = std::function<void(idx_t bytes)>;

//! Parse an HTML file into a DOM as it reads, decoding it per its BOM, <meta> charset or bytes. Returns null when the
//! file is empty. `reserve`, when set, is told the DOM's estimated growth on every read.
XMLDocPtr ParseHTMLFile(FileHandle &handle, const DOMReserve &reserve = nullptr);

} // namespace duckdb
