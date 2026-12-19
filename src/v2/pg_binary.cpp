#include "pg_reader.hpp"
#include "pg_scan.hpp"
#include "pg_type_oids.hpp"
#include "pg_writer.hpp"

#include <cstring>
#include <mutex>

namespace postgres_scanner {

namespace {

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
//! The Postgres type a value of a DuckDB type is read as from a binary COPY file
PgType PgTypeFromLogicalType(const LogicalType &type) {
	auto id = type.GetTypeId();
	switch (id) {
	case LogicalTypeId::DECIMAL:
		return PgType::Decimal(static_cast<uint8_t>(type.GetDecimalWidth()),
		                       static_cast<uint8_t>(type.GetDecimalScale()));
	case LogicalTypeId::ENUM: {
		std::vector<std::string> values;
		for (idx_t i = 0; i < type.GetEnumSize(); i++) {
			values.push_back(type.GetEnumValue(i));
		}
		auto result = PgType::Enum(std::move(values));
		result.sql = type.ToText();
		return result;
	}
	case LogicalTypeId::LIST: {
		auto child_type = type.GetListChildType();
		auto child = PgTypeFromLogicalType(child_type);
		if (child_type.GetTypeId() != LogicalTypeId::LIST) {
			child.oid = PostgresOidOf(child_type.GetTypeId());
		}
		auto result = PgType::List(std::move(child));
		result.sql = type.ToText();
		return result;
	}
	case LogicalTypeId::STRUCT: {
		std::vector<std::string> names;
		std::vector<PgType> children;
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			names.push_back(type.GetStructChildName(i));
			children.push_back(PgTypeFromLogicalType(type.GetStructChildType(i)));
		}
		auto result = PgType::Struct(std::move(names), std::move(children));
		result.sql = type.ToText();
		return result;
	}
	default:
		return PgType::Simple(id, type.ToText());
	}
}

//===--------------------------------------------------------------------===//
// COPY ... TO (FORMAT postgres_binary)
//===--------------------------------------------------------------------===//
struct BinaryCopyBindData {
	PgCopyState copy_state;
	//! The column types, as SQL
	std::vector<std::string> types;
};

struct BinaryCopyFile {
	explicit BinaryCopyFile(FileHandle handle) : handle(std::move(handle)) {
	}
	FileHandle handle;
	std::mutex lock;

	void Write(const std::string &data) {
		std::lock_guard<std::mutex> guard(lock);
		idx_t written = 0;
		while (written < data.size()) {
			auto count = handle.Write(data.data() + written, data.size() - written);
			if (count == 0) {
				ThrowError(ErrorCode::IO, "Failed to write the Postgres binary file");
			}
			written += count;
		}
	}
};

//! The init data: the file, behind a pointer as its mutex does not move
struct BinaryCopyFileRef {
	explicit BinaryCopyFileRef(std::unique_ptr<BinaryCopyFile> file) : file(std::move(file)) {
	}
	std::unique_ptr<BinaryCopyFile> file;
};

void BinaryCopyBind(CopyFunction::CopyToBindInput &input) {
	BinaryCopyBindData bind;
	for (idx_t c = 0; c < input.GetColumnCount(); c++) {
		bind.types.push_back(input.GetColumnType(c).ToText());
	}
	bind.copy_state = PgCopyState::FromContext(input.GetContext(), PgCopyFormat::BINARY);
	input.SetBindData<BinaryCopyBindData>(std::move(bind));
}

void BinaryCopyInit(CopyFunction::CopyToInitInput &input) {
	auto &bind = input.GetBindData<BinaryCopyBindData>();
	auto fs = input.GetContext().GetFileSystem();
	auto handle = fs.OpenFile(input.GetFilePath(), {FileFlags::WRITE, FileFlags::FILE_CREATE_NEW});
	auto file = std::unique_ptr<BinaryCopyFile>(new BinaryCopyFile(std::move(handle)));
	PgCopyWriter writer(bind.copy_state);
	writer.WriteHeader();
	file->Write(writer.buffer);
	input.SetInitData<BinaryCopyFileRef>(std::move(file));
}

void BinaryCopyBatch(CopyFunction::CopyToBatchInput &input) {
	auto &bind = input.GetBindData<BinaryCopyBindData>();
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto collection = input.TakeBatch();
	PgCopyWriter writer(bind.copy_state);
	auto shared = collection.CreateSharedScanState();
	auto worker = collection.CreateWorkerScanState();
	std::vector<LogicalType> types;
	for (auto &type : bind.types) {
		types.push_back(factory.ParseType(type));
	}
	auto chunk = factory.CreateDataChunk(types);
	while (collection.Scan(shared, worker, chunk)) {
		auto count = chunk.GetRowCount();
		if (count == 0) {
			break;
		}
		std::vector<WriteColumn> columns;
		for (idx_t c = 0; c < chunk.GetVectorCount(); c++) {
			auto vec = chunk.GetVector(c);
			vec.Flatten();
			columns.emplace_back(std::move(vec));
		}
		writer.WriteRows(factory, columns, 0, count);
	}
	input.SetBatchData<std::string>(std::move(writer.buffer));
}

void BinaryCopyFlush(CopyFunction::CopyToFlushInput &input) {
	input.GetInitData<BinaryCopyFileRef>().file->Write(input.GetBatchData<std::string>());
}

void BinaryCopyFinalize(CopyFunction::CopyToFinalizeInput &input) {
	auto &bind = input.GetBindData<BinaryCopyBindData>();
	PgCopyWriter writer(bind.copy_state);
	writer.WriteFooter();
	input.GetInitData<BinaryCopyFileRef>().file->Write(writer.buffer);
}

//===--------------------------------------------------------------------===//
// read_postgres_binary, COPY ... FROM (FORMAT postgres_binary)
//===--------------------------------------------------------------------===//
constexpr idx_t DEFAULT_BUFFER_SIZE = 1 << 20;
//! The signature, the flags and the header extension length of a binary COPY file
constexpr idx_t COPY_FILE_HEADER_SIZE = 19;

struct BinaryReadBindData {
	std::string file_path;
	std::vector<PgType> types;
	idx_t buffer_size = DEFAULT_BUFFER_SIZE;
	PgTypeConfig type_config;
};

//! Reads a binary COPY file in buffers that end at a row boundary
class BinaryFileReader {
public:
	BinaryFileReader(Context &context, const BinaryReadBindData &bind)
	    : bind(bind), parser(bind.type_config), handle(OpenForRead(context, bind.file_path)) {
		file_size = handle.Size();
		if (file_size == 0) {
			ThrowError(ErrorCode::IO, "Postgres binary file '" + bind.file_path + "' is empty");
		}
		buffer.resize(bind.buffer_size);
		if (!FillBuffer()) {
			ThrowError(ErrorCode::IO, "Failed to read postgres binary file '" + bind.file_path + "'");
		}
		parser.CheckHeader();
	}

	//! Reads rows into the sinks, the number of rows read
	idx_t Read(std::vector<VectorSink> &sinks, idx_t capacity) {
		idx_t row = 0;
		while (row < capacity && !done) {
			if (!parser.Ready()) {
				if (finished || !FillBuffer()) {
					done = true;
					break;
				}
				continue;
			}
			if (parser.ReadRow(sinks, row)) {
				row++;
			} else {
				// the trailer
				done = true;
			}
		}
		return row;
	}

private:
	static FileHandle OpenForRead(Context &context, const std::string &path) {
		try {
			return context.GetFileSystem().OpenFile(path, {FileFlags::READ});
		} catch (std::exception &ex) {
			// the original reports a file that cannot be opened as an IO error
			ThrowError(ErrorCode::IO, ex.what());
		}
	}

	bool FillBuffer() {
		if (file_offset >= file_size && leftover == 0) {
			finished = true;
			return false;
		}
		if (leftover > 0) {
			std::memmove(buffer.data(), buffer.data() + leftover_offset, leftover);
		}
		idx_t to_read = std::min<idx_t>(buffer.size() - leftover, file_size - file_offset);
		if (to_read > 0) {
			idx_t read = 0;
			while (read < to_read) {
				auto count = handle.ReadAt(buffer.data() + leftover + read, to_read - read, file_offset + read);
				if (count == 0) {
					ThrowError(ErrorCode::IO, "Failed to read postgres binary file '" + bind.file_path + "'");
				}
				read += count;
			}
			file_offset += to_read;
		}
		idx_t total = leftover + to_read;
		if (total == 0) {
			finished = true;
			return false;
		}
		// the first buffer starts with the file header, which is not a row: it is skipped while looking for the row
		// boundaries, but kept in the buffer for CheckHeader
		idx_t scan_offset = header_scanned ? 0 : std::min<idx_t>(COPY_FILE_HEADER_SIZE, total);
		header_scanned = true;
		auto data = reinterpret_cast<const uint8_t *>(buffer.data());
		idx_t valid = FindLastCompleteRow(data + scan_offset, total - scan_offset);
		if (valid > 0) {
			valid += scan_offset;
		} else if (file_offset >= file_size) {
			valid = total;
		} else if (scan_offset > 0) {
			// no complete row fits next to the header: hand the parser just the header, the row is read with the
			// whole buffer on the next fill
			valid = scan_offset;
		} else {
			ThrowError(ErrorCode::IO, "Postgres binary file contains a row larger than the read buffer (" +
			                              std::to_string(buffer.size()) + " bytes). Increase buffer_size.");
		}
		parser.SetBuffer(buffer.data(), valid);
		leftover = total - valid;
		leftover_offset = valid;
		return true;
	}

	static uint32_t ReadBigEndian32(const uint8_t *ptr) {
		return (static_cast<uint32_t>(ptr[0]) << 24) | (static_cast<uint32_t>(ptr[1]) << 16) |
		       (static_cast<uint32_t>(ptr[2]) << 8) | static_cast<uint32_t>(ptr[3]);
	}

	static idx_t FindLastCompleteRow(const uint8_t *buf, idx_t len) {
		const uint8_t *ptr = buf;
		const uint8_t *end = buf + len;
		idx_t last_safe = 0;
		while (ptr + sizeof(int16_t) <= end) {
			auto tuple_count =
			    static_cast<int16_t>((static_cast<uint16_t>(ptr[0]) << 8) | static_cast<uint16_t>(ptr[1]));
			ptr += sizeof(int16_t);
			if (tuple_count <= 0) {
				last_safe = static_cast<idx_t>(ptr - buf);
				break;
			}
			bool row_complete = true;
			for (int16_t c = 0; c < tuple_count; c++) {
				if (ptr + sizeof(int32_t) > end) {
					row_complete = false;
					break;
				}
				auto value_len = static_cast<int32_t>(ReadBigEndian32(ptr));
				ptr += sizeof(int32_t);
				if (value_len > 0) {
					if (ptr + value_len > end) {
						row_complete = false;
						break;
					}
					ptr += value_len;
				}
			}
			if (!row_complete) {
				break;
			}
			last_safe = static_cast<idx_t>(ptr - buf);
		}
		return last_safe;
	}

private:
	const BinaryReadBindData &bind;
	PgBinaryParser parser;
	FileHandle handle;
	std::vector<char> buffer;
	idx_t file_size = 0;
	idx_t file_offset = 0;
	idx_t leftover = 0;
	idx_t leftover_offset = 0;
	bool finished = false;
	bool header_scanned = false;
	bool done = false;
};

struct BinaryReadState {
	std::unique_ptr<BinaryFileReader> reader;
};

void ReadBinaryBind(TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	BinaryReadBindData bind;
	auto path = input.GetConstantArgument(0);
	if (path.IsNull()) {
		ThrowError(ErrorCode::BINDER, "read_postgres_binary requires a file path");
	}
	bind.file_path = path.ToText();
	std::optional<Value> columns;
	auto counts = input.GetArgumentCounts();
	for (auto index = counts.NamedOffset() + counts.named_fixed; index < counts.Total(); index++) {
		auto name = pgutil::Lower(input.GetArgName(index));
		auto value = input.GetConstantArgument(index);
		if (name == "columns") {
			columns = std::move(value);
		} else if (name == "buffer_size") {
			if (!value.IsNull()) {
				bind.buffer_size = value.Get<uint64_t>();
			}
		}
	}
	std::vector<std::pair<std::string, LogicalType>> result_columns;
	if (columns && !columns->IsNull()) {
		auto columns_type = columns->GetLogicalType();
		if (columns_type.GetTypeId() != LogicalTypeId::STRUCT) {
			ThrowError(ErrorCode::BINDER, "read_postgres_binary requires a 'columns' parameter, "
			                              "e.g. columns={col1: 'INTEGER', col2: 'VARCHAR'}");
		}
		for (idx_t i = 0; i < columns->GetChildCount(); i++) {
			auto type_text = columns->GetChild(i).ToText();
			result_columns.emplace_back(columns_type.GetStructChildName(i), factory.ParseType(type_text));
		}
	} else if (input.GetExpectedColumnCount() > 0) {
		// COPY ... FROM: the columns of the table
		for (idx_t i = 0; i < input.GetExpectedColumnCount(); i++) {
			result_columns.emplace_back(input.GetExpectedColumnName(i), input.GetExpectedColumnType(i));
		}
	} else {
		ThrowError(ErrorCode::BINDER, "read_postgres_binary requires a 'columns' parameter, "
		                              "e.g. columns={col1: 'INTEGER', col2: 'VARCHAR'}");
	}
	if (bind.buffer_size == 0) {
		ThrowError(ErrorCode::BINDER, "read_postgres_binary requires a buffer_size larger than 0");
	}
	for (auto &column : result_columns) {
		bind.types.push_back(PgTypeFromLogicalType(column.second));
		input.AddResultColumn(column.first, column.second);
	}
	bind.type_config = PgTypeConfig::FromContext(context);
	input.SetBindData<BinaryReadBindData>(std::move(bind));
}

void ReadBinaryInit(TableFunction::InitGlobalInput &input) {
	auto &bind = input.GetBindData<BinaryReadBindData>();
	BinaryReadState state;
	state.reader = std::make_unique<BinaryFileReader>(input.GetContext(), bind);
	input.SetMaxThreads(1);
	input.SetGlobalState<BinaryReadState>(std::move(state));
}

void ReadBinaryExec(TableFunction::ExecInput &input) {
	auto &bind = input.GetBindData<BinaryReadBindData>();
	auto &state = input.GetGlobalState<BinaryReadState>();
	auto &factory = input.GetContext().GetFactory();
	auto output = input.GetOutputChunk();
	auto capacity = output.GetCapacity();
	std::vector<VectorSink> sinks;
	for (idx_t i = 0; i < output.GetVectorCount(); i++) {
		sinks.emplace_back(output.GetVector(i), bind.types[i], &factory);
		sinks.back().Begin(capacity);
	}
	idx_t rows = state.reader->Read(sinks, capacity);
	for (auto &sink : sinks) {
		sink.Finish(rows);
	}
}

} // namespace

void RegisterPostgresBinaryFunctions(Extension &extension, Factory &factory) {
	auto read = TableFunction::Create(factory);
	read.SetName("read_postgres_binary")
	    .SetBindCallback(ReadBinaryBind)
	    .SetInitGlobalCallback(ReadBinaryInit)
	    .SetExecCallback(ReadBinaryExec);
	read.GetSignature()
	    .AddParameter("file_path", factory.ParseType("VARCHAR"))
	    .AddTypedKwarg("options", "columns", factory.CreateType(LogicalTypeId::ANY))
	    .AddTypedKwarg("options", "buffer_size", factory.ParseType("UBIGINT"));
	read.GetDocs().SetDescription("Reads a file in the binary format of the Postgres COPY statement");
	extension.Register(read);

	auto copy = CopyFunction::Create(factory);
	copy.SetName("postgres_binary")
	    .SetCopyToBindCallback(BinaryCopyBind)
	    .SetCopyToInitCallback(BinaryCopyInit)
	    .SetCopyToBatchCallback(BinaryCopyBatch)
	    .SetCopyToFlushCallback(BinaryCopyFlush)
	    .SetCopyToFinalizeCallback(BinaryCopyFinalize)
	    .SetCopyFromTableFunction("read_postgres_binary");
	extension.Register(copy);
}

} // namespace postgres_scanner
