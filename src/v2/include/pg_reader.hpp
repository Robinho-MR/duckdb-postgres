//===----------------------------------------------------------------------===//
//                         DuckDB
//
// pg_reader.hpp
//
// Reads Postgres results into DuckDB chunks: the binary COPY format and the
// binary and text formats of plain query results.
//===----------------------------------------------------------------------===//

#pragma once

#include "pg_connection.hpp"
#include "pg_types.hpp"

#include <memory>

namespace postgres_scanner {

//! Writes the values of one column (or one child of a nested column) of a chunk
struct VectorSink {
	//! The factory is needed for GEOMETRY, which is read as WKB into a staging BLOB vector
	VectorSink(Vector vec, const PgType &type, Factory *factory = nullptr);

	//! Sizes the vector to hold capacity rows and takes its buffers
	void Begin(idx_t capacity);
	//! Sizes the vector to the rows that were written
	void Finish(idx_t count);
	void Refresh();
	void SetValid(idx_t row) {
		validity[row >> 6] |= uint64_t(1) << (row & 63);
	}
	void SetNull(idx_t row);
	//! LIST: makes room for count more child rows, the offset of the first one
	idx_t ReserveChildren(idx_t count);
	template <class T>
	T *Data() {
		return static_cast<T *>(data);
	}

	Vector vec;
	const PgType *type;
	LogicalTypeId physical;
	void *data = nullptr;
	uint64_t *validity = nullptr;
	std::vector<VectorSink> children;
	//! LIST: the child rows written and allocated
	idx_t child_count = 0;
	idx_t child_capacity = 0;
	//! GEOMETRY: the staging BLOB vector (vec) and the vector it is cast into at Finish
	Factory *factory = nullptr;
	std::shared_ptr<DataChunk> staging;
	std::unique_ptr<Vector> target;
};

class PgBinaryParser {
public:
	explicit PgBinaryParser(PgTypeConfig config) : config(config) {
	}

	void SetBuffer(const char *buf, idx_t len) {
		buffer_ptr = reinterpret_cast<const uint8_t *>(buf);
		end = buffer_ptr + len;
	}
	bool Ready() const {
		return buffer_ptr != nullptr && buffer_ptr < end;
	}
	void Clear() {
		buffer_ptr = nullptr;
		end = nullptr;
	}
	void CheckHeader();
	//! Reads a row of the COPY data, false at the trailer
	bool ReadRow(std::vector<VectorSink> &sinks, idx_t row);
	//! Skips a row of the COPY data, false at the trailer
	bool SkipRow();
	//! Parses a value of value_len bytes (-1 for NULL)
	void ParseValue(VectorSink &sink, int32_t value_len, idx_t row);

private:
	template <class T>
	T ReadInteger();
	const char *ReadString(idx_t length);
	void ReadValue(VectorSink &sink, idx_t row);
	void ReadArray(VectorSink &sink, idx_t row, idx_t current_count, const uint32_t *dimensions, uint32_t ndim);
	void ReadGeometricType(VectorSink &sink, idx_t row);
	template <class T>
	bool ReadDecimal(T &result, uint8_t width, uint8_t scale);
	bool ReadNumericAsDouble(double &result);
	bool HandleNonFinite(VectorSink &sink, idx_t row, uint16_t sign);

private:
	const uint8_t *buffer_ptr = nullptr;
	const uint8_t *end = nullptr;
	PgTypeConfig config;
};

//! Parses the text output of a Postgres value of a type, into a vector
void ParseTextValue(Factory &factory, VectorSink &sink, std::string_view text, idx_t row,
                    bool numeric_nan_as_null = false);

} // namespace postgres_scanner
