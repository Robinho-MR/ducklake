#include "ducklake_v2.hpp"

#include <algorithm>
#include <cctype>
#include <random>

namespace ducklake_v2 {

std::string SQLString(const std::string &text) {
	std::string result = "'";
	for (auto c : text) {
		if (c == '\'') {
			result += "''";
		} else {
			result += c;
		}
	}
	return result + "'";
}

std::string SQLIdentifier(const std::string &text) {
	std::string result = "\"";
	for (auto c : text) {
		if (c == '"') {
			result += "\"\"";
		} else {
			result += c;
		}
	}
	return result + "\"";
}

bool HasColumnNamed(const std::vector<DLColumn> &columns, const std::string &name) {
	for (auto &column : columns) {
		if (Lower(column.name) == Lower(name)) {
			return true;
		}
	}
	return false;
}

std::string Lower(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return text;
}

std::string GenerateUUID() {
	thread_local std::mt19937_64 generator(std::random_device {}());
	uint64_t high = generator();
	uint64_t low = generator();
	// version 4, variant 1
	high = (high & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
	low = (low & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
	char buffer[37];
	snprintf(buffer, sizeof(buffer), "%08x-%04x-%04x-%04x-%012llx", static_cast<uint32_t>(high >> 32),
	         static_cast<uint32_t>((high >> 16) & 0xFFFF), static_cast<uint32_t>(high & 0xFFFF),
	         static_cast<uint32_t>(low >> 48), static_cast<unsigned long long>(low & 0xFFFFFFFFFFFFULL));
	return buffer;
}

std::string ToDuckLakeType(const LogicalType &type) {
	auto name = std::string(type.GetName());
	if (Lower(name) == "json") {
		return "json";
	}
	switch (type.GetTypeId()) {
	case LogicalTypeId::SQLNULL:
		return "null";
	case LogicalTypeId::BOOLEAN:
		return "boolean";
	case LogicalTypeId::TINYINT:
		return "int8";
	case LogicalTypeId::SMALLINT:
		return "int16";
	case LogicalTypeId::INTEGER:
		return "int32";
	case LogicalTypeId::BIGINT:
		return "int64";
	case LogicalTypeId::HUGEINT:
		return "int128";
	case LogicalTypeId::UTINYINT:
		return "uint8";
	case LogicalTypeId::USMALLINT:
		return "uint16";
	case LogicalTypeId::UINTEGER:
		return "uint32";
	case LogicalTypeId::UBIGINT:
		return "uint64";
	case LogicalTypeId::UHUGEINT:
		return "uint128";
	case LogicalTypeId::FLOAT:
		return "float32";
	case LogicalTypeId::DOUBLE:
		return "float64";
	case LogicalTypeId::DECIMAL:
		return "decimal(" + std::to_string(type.GetDecimalWidth()) + "," + std::to_string(type.GetDecimalScale()) + ")";
	case LogicalTypeId::DATE:
		return "date";
	case LogicalTypeId::TIME:
		return "time";
	case LogicalTypeId::TIME_NS:
		return "time_ns";
	case LogicalTypeId::TIME_TZ:
		return "timetz";
	case LogicalTypeId::TIMESTAMP:
		return "timestamp";
	case LogicalTypeId::TIMESTAMP_MS:
		return "timestamp_ms";
	case LogicalTypeId::TIMESTAMP_NS:
		return "timestamp_ns";
	case LogicalTypeId::TIMESTAMP_SEC:
		return "timestamp_s";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "timestamptz";
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return "timestamptz_ns";
	case LogicalTypeId::INTERVAL:
		return "interval";
	case LogicalTypeId::VARCHAR:
		if (type.GetParamCount() > 0) {
			throw InvalidInputException("Collations are not supported in DuckLake storage");
		}
		return "varchar";
	case LogicalTypeId::BLOB:
		return "blob";
	case LogicalTypeId::UUID:
		return "uuid";
	case LogicalTypeId::GEOMETRY:
		return "geometry";
	case LogicalTypeId::VARIANT:
		return "variant";
	case LogicalTypeId::STRUCT:
		return "struct";
	case LogicalTypeId::LIST:
		return "list";
	case LogicalTypeId::MAP:
		return "map";
	default:
		throw InvalidInputException("Failed to convert DuckDB type to DuckLake - unsupported type " + type.ToText());
	}
}

void CheckTypeForVersion(const std::string &version, const LogicalType &type) {
	switch (type.GetTypeId()) {
	case LogicalTypeId::SQLNULL:
		if (version == DUCKLAKE_VERSION_1_0) {
			throw InvalidInputException("DuckLake " + version +
			                            " does not support the NULL type - attach with AUTOMATIC_MIGRATION set to "
			                            "TRUE to migrate the catalog to a newer version");
		}
		break;
	case LogicalTypeId::LIST:
		CheckTypeForVersion(version, type.GetListChildType());
		break;
	case LogicalTypeId::MAP:
		CheckTypeForVersion(version, type.GetMapKeyType());
		CheckTypeForVersion(version, type.GetMapValueType());
		break;
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			CheckTypeForVersion(version, type.GetStructChildType(i));
		}
		break;
	default:
		break;
	}
}

std::string FromDuckLakeType(const std::string &type) {
	static const std::pair<const char *, const char *> TYPES[] = {{"boolean", "BOOLEAN"},
	                                                              {"int8", "TINYINT"},
	                                                              {"int16", "SMALLINT"},
	                                                              {"int32", "INTEGER"},
	                                                              {"int64", "BIGINT"},
	                                                              {"int128", "HUGEINT"},
	                                                              {"uint8", "UTINYINT"},
	                                                              {"uint16", "USMALLINT"},
	                                                              {"uint32", "UINTEGER"},
	                                                              {"uint64", "UBIGINT"},
	                                                              {"uint128", "UHUGEINT"},
	                                                              {"float32", "FLOAT"},
	                                                              {"float64", "DOUBLE"},
	                                                              {"date", "DATE"},
	                                                              {"time", "TIME"},
	                                                              {"time_ns", "TIME_NS"},
	                                                              {"timetz", "TIMETZ"},
	                                                              {"timestamp", "TIMESTAMP"},
	                                                              {"timestamp_ms", "TIMESTAMP_MS"},
	                                                              {"timestamp_ns", "TIMESTAMP_NS"},
	                                                              {"timestamp_s", "TIMESTAMP_S"},
	                                                              {"timestamptz", "TIMESTAMPTZ"},
	                                                              {"timestamptz_ns", "TIMESTAMPTZ_NS"},
	                                                              {"interval", "INTERVAL"},
	                                                              {"varchar", "VARCHAR"},
	                                                              {"blob", "BLOB"},
	                                                              {"uuid", "UUID"},
	                                                              {"json", "JSON"},
	                                                              {"geometry", "GEOMETRY"},
	                                                              {"variant", "VARIANT"},
	                                                              {"null", "\"NULL\""}};
	auto lower = Lower(type);
	for (auto &entry : TYPES) {
		if (lower == entry.first) {
			return entry.second;
		}
	}
	if (lower.rfind("decimal(", 0) == 0) {
		return "DECIMAL" + type.substr(7);
	}
	throw InvalidInputException("Failed to parse DuckLake type - unsupported type '" + type + "'");
}

void ExecuteAll(Connection &conn, const std::string &sql) {
	auto statements = conn.ParseSQL(sql);
	while (auto statement = statements.Next()) {
		conn.Execute(statement).Drain();
	}
}

std::vector<std::vector<Value>> FetchAll(QueryResult result) {
	std::vector<std::vector<Value>> rows;
	while (true) {
		auto chunk = result.FetchChunk();
		if (!chunk || chunk.GetRowCount() == 0) {
			break;
		}
		std::vector<Vector> vectors;
		for (idx_t c = 0; c < chunk.GetVectorCount(); c++) {
			vectors.push_back(chunk.GetVector(c));
		}
		for (idx_t r = 0; r < chunk.GetRowCount(); r++) {
			std::vector<Value> row;
			for (auto &vector : vectors) {
				row.push_back(vector.GetValue(r));
			}
			rows.push_back(std::move(row));
		}
	}
	return rows;
}

int64_t GetInt(const Value &value, int64_t null_value) {
	if (value.IsNull()) {
		return null_value;
	}
	return std::stoll(value.ToText());
}

std::string GetText(const Value &value) {
	if (value.IsNull()) {
		return std::string();
	}
	return value.ToText();
}

} // namespace ducklake_v2

namespace ducklake_v2 {

std::string ReplaceText(std::string text, const std::string &from, const std::string &to) {
	for (auto pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + to.size())) {
		text.replace(pos, from.size(), to);
	}
	return text;
}

} // namespace ducklake_v2
