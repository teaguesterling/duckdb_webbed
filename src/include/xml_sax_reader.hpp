#pragma once

#include "duckdb.hpp"
#include "xml_parse_error.hpp"
#include "xml_schema_inference.hpp"
#include "duckdb/common/file_system.hpp"
#include <libxml/parser.h>
#include <future>
#include <string>
#include <vector>

namespace duckdb {

// Streams an XML file through libxml2's tree builder, building only record subtrees and their
// ancestors.
class XMLRecordStream {
public:
	// keep_records leaves completed records in the document for TakeDocument. max_records > 0 stops
	// the parse once that many records complete. prefix holds bytes already read from file, parsed first.
	XMLRecordStream(std::unique_ptr<FileHandle> file, const std::string &filename, const XMLSchemaOptions &options,
	                idx_t max_records = 0, bool keep_records = false, std::string prefix = std::string());
	~XMLRecordStream();

	XMLRecordStream(const XMLRecordStream &) = delete;
	XMLRecordStream &operator=(const XMLRecordStream &) = delete;

	// Parse the next chunk of the file, adding any records it completes to Records(). Returns false
	// once the document ends or max_records is reached. Throws on malformed XML.
	bool ParseChunk();

	// Read the next part of the file while the parser works on the current one. Only for a stream read to its end:
	// a stream that stops early would wait on, and download, a read it never parses.
	// A pipe never prefetches, since its read can block until the writer closes it and a parse error would wait on it.
	void PrefetchReads() {
#if !defined(DUCKDB_NO_THREADS) && (!defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__))
		prefetch = file->CanSeek();
#endif
	}

	const std::vector<xmlNodePtr> &Records() const {
		return state.records;
	}

	// The root element's name and default namespace, set when its start tag is parsed
	const std::string &RootName() const {
		return state.root_name;
	}
	const std::string &RootDefaultNamespace() const {
		return state.root_default_namespace;
	}

	// Free the records returned so far, along with finished elements outside any record.
	void ReleaseRecords();

	// Hand over the document holding the kept records. Valid once parsing stops.
	xmlDocPtr TakeDocument();

	// Callback state, public for the libxml2 handlers in the implementation file.
	struct State {
		std::string record_tag;
		// A record_element path, matched against the local names of the open elements
		bool use_record_path = false;
		RecordPath record_path;
		std::vector<std::string> open_names;
		std::string root_name;
		std::string root_default_namespace;
		std::string root_element;
		bool root_is_record = false;
		bool keep_records = false;
		idx_t max_records = 0;
		idx_t max_record_bytes = 0;
		// Input bytes handed to the parser before the current chunk, and those it had consumed by then.
		idx_t fed_bytes = 0;
		idx_t consumed_bytes = 0;
		// consumed_bytes when the open record's start tag began to buffer, and the expanded size of the entity
		// references it holds, which libxml2 keeps as references and expands when the record is read.
		idx_t record_start_bytes = 0;
		idx_t record_entity_bytes = 0;
		// The same for a kept inference sample, from its first record on.
		bool sample_started = false;
		idx_t sample_start_bytes = 0;
		idx_t sample_entity_bytes = 0;
		// A callback found the open record over max_record_bytes and stopped the parser.
		bool record_too_large = false;

		int depth = 0;
		int record_depth = 0;
		int root_depth = 0;
		// Depth of the outermost open xsi:nil="true" element outside a record. DOM drops its children, so no
		// record starts beneath it.
		int nil_depth = 0;
		bool root_done = false;
		bool stopped = false;
		idx_t records_completed = 0;
		// Per open element: whether a record started inside it, so keep_records leaves it in place.
		std::vector<bool> holds_record;

		std::vector<xmlNodePtr> records;
		std::vector<xmlNodePtr> garbage;
	};

private:
	// The parser gets 64 KiB at a time. The file is read in larger reads, because on S3 or HTTP each read is a request
	// of its own (httpfs does not buffer). The first read is 1 MiB, so the parse starts soon and a sample that stops
	// early reads little. Each next read is double the last, up to 8 MiB, which each open stream holds (#285).
	static constexpr idx_t CHUNK_SIZE = 65536;
	static constexpr idx_t FIRST_READ_SIZE = idx_t(1) << 20;
	static constexpr idx_t MAX_READ_SIZE = idx_t(8) << 20;

	void CheckMemory();
	[[noreturn]] void ThrowParseError();
	void StartPrefetch();

	std::string filename;
	std::unique_ptr<FileHandle> file;
	xmlSAXHandler handler;
	xmlParserCtxtPtr ctxt = nullptr;
	State state;
	XMLParseFailure failure;
	// Bytes read from file that the parser has not taken yet. It starts with the prefix the caller read.
	std::string unread;
	idx_t unread_offset = 0;
	idx_t next_read_size = FIRST_READ_SIZE;
	bool finished = false;
	bool prefetch = false;
	// The read in flight and the buffer it fills, swapped into unread once the parser has taken unread.
	std::string prefetch_buffer;
	std::future<int64_t> prefetched;
};

class SAXStreamReader {
public:
	// Infer the schema from the first sample_size records. report, when given, learns whether any
	// record matched and what the root element is.
	static std::vector<XMLColumnInfo> InferSchemaFromStream(FileSystem &fs, const std::string &filename,
	                                                        const XMLSchemaOptions &options,
	                                                        RecordMatchReport *report = nullptr);

	// inference_mode := 'sax': stream every record and infer what DOM inference infers over the whole
	// file, holding one chunk of records at a time instead of the document.
	static std::vector<XMLColumnInfo> InferSchemaFullPass(FileSystem &fs, const std::string &filename,
	                                                      const XMLSchemaOptions &options,
	                                                      RecordMatchReport *report = nullptr);

	// Opt-in second bind-time pass (sample_size <= 0): stream the whole file and widen to VARCHAR any
	// column whose out-of-sample values don't cast to the sampled type, and append child elements first
	// seen past the sample. Memory stays bounded by one chunk of records.
	static void WidenSchemaForOutOfSampleValues(FileSystem &fs, const std::string &filename,
	                                            const XMLSchemaOptions &options, std::vector<XMLColumnInfo> &columns);
};

} // namespace duckdb
