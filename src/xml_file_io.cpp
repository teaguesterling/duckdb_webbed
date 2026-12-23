#include "xml_file_io.hpp"

#include "duckdb/common/file_open_flags.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb_compat.hpp"
#include "html_encoding_sniffer.hpp"
#include "xml_in_memory_reader.hpp"
#include "xml_utils.hpp"

#include <algorithm>
#include <cstring>
#include <exception>

namespace duckdb {

idx_t DOMsThatFit(ClientContext &context, idx_t file_size, idx_t bytes_per_file_byte) {
	// Divided in two steps so the product can't overflow
	auto memory = BufferManager::GetBufferManager(context).GetMaxMemory();
	return memory / bytes_per_file_byte / MaxValue<idx_t>(file_size, 1);
}

static bool IsDOMCostSpace(char c) {
	return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

void DOMCostCounter::SetEncoding(const std::string &name) {
	auto upper = StringUtil::Upper(name);
	utf16 = upper == "UTF-16LE" ? 1 : upper == "UTF-16BE" ? 2 : 0;
	all_high = StringUtil::StartsWith(upper, "ISO-2022");
	check_utf8 = upper == "UTF-8";
}

void DOMCostCounter::Feed(const char *data, idx_t size) {
	if (utf16 == 0) {
		FeedBytes(data, size);
		bytes += size;
		return;
	}
	// One byte for a unit under 0x80, and one high byte for any other, which converts to up to three bytes
	char narrow[4096];
	idx_t used = 0;
	for (idx_t i = 0; i < size; i++) {
		auto byte = static_cast<unsigned char>(data[i]);
		if (!has_half) {
			half = byte;
			has_half = true;
			continue;
		}
		has_half = false;
		auto low = utf16 == 1 ? half : byte;
		auto high = utf16 == 1 ? byte : half;
		if (used + 1 > sizeof(narrow)) {
			FeedBytes(narrow, used);
			used = 0;
		}
		if (high == 0 && low < 0x80) {
			narrow[used++] = static_cast<char>(low);
		} else {
			narrow[used++] = static_cast<char>(0x80);
		}
	}
	FeedBytes(narrow, used);
	bytes += size;
}

void DOMCostCounter::FeedBytes(const char *data, idx_t size) {
	for (idx_t i = 0; i < size; i++) {
		char c = data[i];
		bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
		auto byte = static_cast<unsigned char>(c);
		if (byte >= 0x80 || all_high) {
			high_bytes++;
		}
		if (check_utf8 && !invalid_utf8) {
			// The well-formed byte sequences of Unicode's table 3-7. The lead byte limits the first continuation byte,
			// which rules out overlong forms, encoded surrogates and code points over U+10FFFF (#328).
			if (continuation > 0) {
				if (byte >= next_low && byte <= next_high) {
					continuation--;
					next_low = 0x80;
					next_high = 0xBF;
				} else {
					invalid_utf8 = true;
				}
			} else if (byte >= 0x80) {
				if (byte < 0xC2 || byte > 0xF4) {
					invalid_utf8 = true;
				} else {
					continuation = byte < 0xE0 ? 1 : byte < 0xF0 ? 2 : 3;
					next_low = byte == 0xE0 ? 0xA0 : byte == 0xF0 ? 0x90 : 0x80;
					next_high = byte == 0xED ? 0x9F : byte == 0xF4 ? 0x8F : 0xBF;
				}
			}
		}
		// Nodes ignore the tag state, so a quote left open in a script can't hide the elements after it.
		if ((last == '<' && (letter || c == '!' || c == '?')) || (last == '>' && c != '<')) {
			nodes++;
		}
		if (in_tag) {
			if (quote) {
				if (c == quote) {
					quote = '\0';
					after_space = true;
				} else {
					value_bytes++;
				}
			} else if (c == '>') {
				in_tag = false;
			} else if (IsDOMCostSpace(c)) {
				after_space = true;
				unquoted = false;
			} else if (c == '=') {
				values++;
				after_equals = true;
				after_space = false;
				if (strcmp(name, "id") == 0 || strcmp(name, "name") == 0 || strcmp(name, "xml:id") == 0) {
					ids++;
				}
				// The next '=' needs a fresh name to count as an id
				name_size = 0;
				name[0] = '\0';
			} else if (after_equals) {
				after_equals = false;
				after_space = false;
				if (c == '"' || c == '\'') {
					quote = c;
				} else {
					unquoted = true;
					value_bytes++;
				}
			} else {
				if (after_space && c != '/') {
					attributes++;
					if (++tag_attributes > DOM_UNCROWDED_ATTRIBUTES) {
						crowded_attributes++;
					}
					name_size = 0;
					unquoted = false;
				} else if (unquoted) {
					value_bytes++;
				}
				if (!unquoted && name_size < sizeof(name) - 1) {
					name[name_size++] = letter ? static_cast<char>(c | 0x20) : c;
					name[name_size] = '\0';
				}
				// '/' separates attributes as a space does, except inside an unquoted value
				after_space = c == '/' && !unquoted;
			}
		} else if (last == '<' && letter) {
			in_tag = true;
			after_equals = false;
			after_space = false;
			unquoted = false;
			tag_attributes = 0;
			name_size = 0;
			name[0] = '\0';
		}
		last = c;
	}
}

vector<OpenFileInfo> GlobFilePatterns(FileSystem &fs, const vector<string> &patterns, bool allow_empty) {
	vector<OpenFileInfo> files;
	for (const auto &pattern : patterns) {
		// Sorted for an order independent of the filesystem, as read_csv does. Readers keep it across threads.
		auto matched = fs.Glob(pattern);
		if (matched.empty()) {
			if (allow_empty) {
				continue;
			}
			throw IOException("No files found that match the pattern \"%s\"", pattern);
		}
		std::sort(matched.begin(), matched.end(),
		          [](const OpenFileInfo &a, const OpenFileInfo &b) { return a.path < b.path; });
		for (auto &file : matched) {
			files.push_back(std::move(file));
		}
	}
	return files;
}

optional_idx GlobbedFileSize(const OpenFileInfo &file) {
	if (!file.extended_info) {
		return optional_idx();
	}
	auto entry = file.extended_info->options.find("file_size");
	if (entry == file.extended_info->options.end() || entry->second.IsNull()) {
		return optional_idx();
	}
	return optional_idx(entry->second.GetValue<idx_t>());
}

idx_t MaximumFileSizeParameter(const Value &value) {
	auto size = value.GetValue<int64_t>();
	if (size < 0) {
		throw InvalidInputException("maximum_file_size must be non-negative");
	}
	return static_cast<idx_t>(size);
}

unique_ptr<FileHandle> OpenXMLFile(FileSystem &fs, const string &path, const string &compression) {
	return fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | CompatFileCompressionTypeFromString(compression));
}

// Reads in chunks of at most 1 GiB, because some platforms cap one read at INT_MAX bytes. A short read is legal on
// network handles, so only a non-positive return ends the loop.
static void ReadExactly(FileHandle &handle, char *data, idx_t size) {
	idx_t offset = 0;
	while (offset < size) {
		idx_t want = MinValue<idx_t>(size - offset, idx_t(1) << 30);
		int64_t got = handle.Read(data + offset, want);
		if (got <= 0) {
			throw IOException("Could not read from file \"%s\": unexpected end of file at offset %llu of %llu",
			                  handle.path, offset, size);
		}
		offset += UnsafeNumericCast<idx_t>(got);
	}
}

bool ReadXMLFile(FileHandle &handle, idx_t max_size, string &content) {
	// A seekable handle reports the size of the bytes it reads. A decompressing handle or a pipe doesn't.
	if (handle.CanSeek()) {
		auto size = handle.GetFileSize();
		if (size > max_size) {
			return false;
		}
		content.resize(size);
		ReadExactly(handle, &content[0], size);
		return true;
	}
	constexpr idx_t CHUNK_SIZE = idx_t(1) << 20;
	content.clear();
	while (true) {
		auto offset = content.size();
		auto room = max_size - offset;
		// Ask for one byte past the limit so a file of exactly max_size bytes isn't rejected.
		auto want = room < CHUNK_SIZE ? room + 1 : CHUNK_SIZE;
		content.resize(offset + want);
		int64_t got = handle.Read(&content[offset], want);
		if (got < 0) {
			throw IOException("Could not read from file \"%s\"", handle.path);
		}
		content.resize(offset + UnsafeNumericCast<idx_t>(got));
		if (content.size() > max_size) {
			return false;
		}
		if (got == 0) {
			return true;
		}
	}
}

bool ParsesFromHandle(FileHandle &handle) {
	return handle.CanSeek() && handle.GetFileSize() > (idx_t(16) << 20);
}

// Fills `buffer` from the handle until it holds `size` bytes or the file ends, and returns how many it read.
static idx_t ReadUpTo(FileHandle &handle, char *buffer, idx_t size) {
	idx_t filled = 0;
	while (filled < size) {
		int64_t got = handle.Read(buffer + filled, size - filled);
		if (got < 0) {
			throw IOException("Could not read from file \"%s\"", handle.path);
		}
		if (got == 0) {
			break;
		}
		filled += UnsafeNumericCast<idx_t>(got);
	}
	return filled;
}

// Reads the file's first bytes into `prefix` and chooses its HTML encoding. A BOM or <meta> in the first bytes
// decides it. Otherwise the encoding needs every byte, and up to SNIFF_KEEP_BYTES are kept in `prefix`, which the
// parse replays before it reads the handle on, so a pipe, which can't rewind, is read once and judged by those bytes.
// A larger seekable file is sniffed to its end without keeping the rest and rewound, leaving `prefix` empty.
static std::string DetectHTMLHandleEncoding(FileHandle &handle, std::string &prefix) {
	constexpr idx_t CHUNK_SIZE = idx_t(1) << 20;
	constexpr idx_t SNIFF_KEEP_BYTES = CHUNK_SIZE;
	prefix.resize(XMLUtils::HTML_ENCODING_HEAD_BYTES);
	prefix.resize(ReadUpTo(handle, &prefix[0], prefix.size()));
	auto encoding = XMLUtils::DeclaredHTMLEncoding(prefix.data(), prefix.size());
	if (!encoding.empty()) {
		return encoding;
	}
	UndeclaredEncodingSniffer sniffer;
	sniffer.Feed(prefix.data(), prefix.size());
	while (prefix.size() < SNIFF_KEEP_BYTES) {
		auto offset = prefix.size();
		prefix.resize(offset + CHUNK_SIZE);
		auto got = ReadUpTo(handle, &prefix[offset], CHUNK_SIZE);
		prefix.resize(offset + got);
		if (got == 0) {
			return sniffer.Encoding();
		}
		sniffer.Feed(prefix.data() + offset, got);
	}
	if (!handle.CanSeek()) {
		return sniffer.Encoding();
	}
	std::string().swap(prefix);
	std::string chunk(CHUNK_SIZE, '\0');
	while (true) {
		auto got = ReadUpTo(handle, &chunk[0], CHUNK_SIZE);
		if (got == 0) {
			break;
		}
		sniffer.Feed(chunk.data(), got);
	}
	handle.Reset();
	return sniffer.Encoding();
}

// libxml2 asks for a few KB per call. On S3 or HTTP each handle read is a request of its own, because httpfs does not
// buffer. So the parse reads the handle in large reads: the first is 1 MiB, so the parse starts soon, and each next
// read is double the last, up to 32 MiB (#285).
static constexpr idx_t HANDLE_FIRST_READ_SIZE = idx_t(1) << 20;
static constexpr idx_t HANDLE_MAX_READ_SIZE = idx_t(32) << 20;

struct FileHandleReader {
	explicit FileHandleReader(FileHandle &handle) : handle(handle) {
	}
	FileHandle &handle;
	// Bytes read from the handle that the parse has not taken yet. It starts with the bytes the encoding sniff read.
	std::string unread;
	idx_t unread_offset = 0;
	idx_t next_read_size = HANDLE_FIRST_READ_SIZE;
	std::exception_ptr error;
	// Set when the parse reserves its DOM's estimated memory as it reads.
	DOMReserve reserve;
	DOMCostCounter cost;
	idx_t reserved = 0;

	int Delivered(const char *buffer, idx_t got) {
		if (reserve && got > 0) {
			cost.Feed(buffer, got);
			auto estimate = cost.Estimate();
			reserve(estimate - reserved);
			reserved = estimate;
		}
		return NumericCast<int>(got);
	}
};

// libxml2 calls this from C frames, so a read error is held and rethrown once the parse returns.
static int FileHandleReaderRead(void *context, char *buffer, int len) {
	auto &reader = *static_cast<FileHandleReader *>(context);
	try {
		if (reader.unread_offset == reader.unread.size()) {
			auto read_size = reader.next_read_size;
			reader.next_read_size = MinValue<idx_t>(read_size * 2, HANDLE_MAX_READ_SIZE);
			reader.unread.resize(read_size);
			auto got = reader.handle.Read(&reader.unread[0], read_size);
			if (got < 0) {
				throw IOException("Could not read from file \"%s\"", reader.handle.path);
			}
			reader.unread.resize(UnsafeNumericCast<idx_t>(got));
			reader.unread_offset = 0;
		}
		auto take = MinValue<idx_t>(UnsafeNumericCast<idx_t>(len), reader.unread.size() - reader.unread_offset);
		memcpy(buffer, reader.unread.data() + reader.unread_offset, take);
		reader.unread_offset += take;
		return reader.Delivered(buffer, take);
	} catch (...) {
		reader.error = std::current_exception();
		return -1;
	}
}

XMLDocRAII ParseXMLFile(FileHandle &handle, bool is_html, XMLParseFailure *failure) {
	FileHandleReader reader(handle);
	std::string html_encoding = is_html ? DetectHTMLHandleEncoding(handle, reader.unread) : "UTF-8";
	XMLDocRAII doc(FileHandleReaderRead, &reader, is_html, html_encoding, failure, handle.path.c_str());
	if (reader.error) {
		std::rethrow_exception(reader.error);
	}
	return doc;
}

XMLDocPtr ParseHTMLFile(FileHandle &handle, const DOMReserve &reserve) {
	FileHandleReader reader(handle);
	reader.reserve = reserve;
	std::string encoding = DetectHTMLHandleEncoding(handle, reader.unread);
	reader.cost.converted = encoding != "UTF-8";
	reader.cost.SetEncoding(encoding);
	XMLDocPtr doc;
	try {
		doc = XMLUtils::ParseHTMLDocument(FileHandleReaderRead, &reader, encoding);
	} catch (...) {
		// A failed read ends the parse early, which libxml2 may report as an error of its own.
		if (reader.error) {
			std::rethrow_exception(reader.error);
		}
		throw;
	}
	if (reader.error) {
		std::rethrow_exception(reader.error);
	}
	return doc;
}

} // namespace duckdb
