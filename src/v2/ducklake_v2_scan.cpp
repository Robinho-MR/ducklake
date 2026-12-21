#include "ducklake_v2.hpp"

#include <cctype>
#include <set>
#include <cmath>
#include <cstdio>

#include <algorithm>

namespace ducklake_v2 {

//===--------------------------------------------------------------------===//
// The scan: the data files of a table, read by read_parquet
//===--------------------------------------------------------------------===//
namespace {

struct ScanFile {
	std::string path;
	//! Unknown for a compacted file read at an older snapshot
	std::optional<int64_t> row_count;
	std::optional<std::string> filter_query;
	//! By quoted column path, then by statistic name
	std::map<std::string, std::map<std::string, std::string>> column_statistics;
	//! The row id of the first row of the file, and the snapshot that added it, unless unknown
	std::optional<int64_t> row_id_start;
	std::optional<int64_t> snapshot_id;
	//! For a file added without the field ids of the table: the field id of each of its columns, by quoted path
	std::map<std::string, int64_t> field_ids;
	//! The value of each column read from a hive partition of the path, by column name; nothing for NULL
	std::map<std::string, std::optional<std::string>> hive_values;
	//! Whether the bounds of the column statistics are those of the rows the scan reads from the file
	bool column_statistics_exact = false;
	//! Whether the file is of the transaction: its rows are not in the committed table statistics
	bool local = false;
	//! For a committed file of the current partition spec: the value of its bucket keys, by key index; nothing for
	//! NULL
	std::map<idx_t, std::optional<std::string>> partition_values;
};

constexpr const char *COLUMN_STATISTICS_TYPE = "MAP(VARCHAR, MAP(VARCHAR, VARCHAR))";

//! A bucket key of the partition spec, which the equality and IN filters of its column fold into buckets
struct BucketKey {
	//! The column of the table and the partition key index
	idx_t column = 0;
	idx_t key_index = 0;
	DLColumn definition;
	idx_t bucket_count = 0;
};

struct ScanData {
	std::vector<ScanFile> files;
	std::vector<BucketKey> bucket_keys;
	//! Whether the table has the rowid and snapshot_id virtual columns, which a column of the name shadows
	bool row_id = true;
	bool snapshot_id = true;
};

struct ScanState {
	idx_t next = 0;
};

void ScanInitGlobal(TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<ScanState>();
}

void ScanExec(TableFunction::ExecInput &input) {
	auto &data = input.GetBindData<ScanData>();
	auto &state = input.GetGlobalState<ScanState>();
	auto &factory = input.GetContext().GetFactory();
	auto chunk = input.GetOutputChunk();
	auto files = chunk.GetVector(0);
	auto count = std::min<idx_t>(data.files.size() - state.next, chunk.GetCapacity());
	files.SetSize(count);
	for (idx_t row = 0; row < count; row++) {
		auto &file = data.files[state.next++];
		std::vector<std::pair<std::string, Value>> fields;
		fields.emplace_back("filename", Value::Create(factory, varchar_t(file.path)));
		fields.emplace_back("row_count", file.row_count ? Value::Create(factory, static_cast<uint64_t>(*file.row_count))
		                                                : Value::CreateNull(factory, factory.ParseType("UBIGINT")));
		fields.emplace_back("filter_query", file.filter_query
		                                        ? Value::Create(factory, varchar_t(*file.filter_query))
		                                        : Value::CreateNull(factory, factory.ParseType("VARCHAR")));
		if (file.column_statistics.empty()) {
			fields.emplace_back("column_statistics",
			                    Value::CreateNull(factory, factory.ParseType(COLUMN_STATISTICS_TYPE)));
		} else {
			std::vector<std::pair<Value, Value>> columns;
			for (auto &column : file.column_statistics) {
				std::vector<std::pair<Value, Value>> stats;
				for (auto &stat : column.second) {
					stats.emplace_back(Value::Create(factory, varchar_t(stat.first)),
					                   Value::Create(factory, varchar_t(stat.second)));
				}
				columns.emplace_back(Value::Create(factory, varchar_t(column.first)), Value::CreateMap(factory, stats));
			}
			fields.emplace_back("column_statistics", Value::CreateMap(factory, columns));
		}
		// as text, which the scan casts to the type of each column
		auto text = [&](const std::optional<std::string> &value) {
			return value ? Value::Create(factory, varchar_t(*value))
			             : Value::CreateNull(factory, factory.ParseType("VARCHAR"));
		};
		auto number = [&](const std::optional<int64_t> &value) {
			return text(value ? std::optional<std::string>(std::to_string(*value)) : std::nullopt);
		};
		std::vector<std::pair<Value, Value>> column_values;
		if (data.row_id) {
			column_values.emplace_back(Value::Create(factory, varchar_t("rowid")), number(file.row_id_start));
		}
		if (data.snapshot_id) {
			column_values.emplace_back(Value::Create(factory, varchar_t("snapshot_id")), number(file.snapshot_id));
		}
		for (auto &entry : file.hive_values) {
			column_values.emplace_back(Value::Create(factory, varchar_t(entry.first)), text(entry.second));
		}
		fields.emplace_back("column_values", column_values.empty()
		                                         ? Value::CreateNull(factory, factory.ParseType("MAP(VARCHAR, VARCHAR)"))
		                                         : Value::CreateMap(factory, column_values));
		if (file.field_ids.empty()) {
			fields.emplace_back("field_ids", Value::CreateNull(factory, factory.ParseType("MAP(VARCHAR, INTEGER)")));
			fields.emplace_back("replace_field_ids", Value::CreateNull(factory, factory.ParseType("BOOLEAN")));
		} else {
			std::vector<std::pair<Value, Value>> field_ids;
			for (auto &entry : file.field_ids) {
				field_ids.emplace_back(Value::Create(factory, varchar_t(entry.first)),
				                       Value::Create(factory, static_cast<int32_t>(entry.second)));
			}
			fields.emplace_back("field_ids", Value::CreateMap(factory, field_ids));
			// an added file is read by its name map alone, as in the original: its own field ids may be another
			// table's
			fields.emplace_back("replace_field_ids", Value::Create(factory, true));
		}
		fields.emplace_back("column_statistics_exact", Value::Create(factory, file.column_statistics_exact));
		files.SetValue(row, Value::CreateStruct(factory, fields));
	}
}

//! The rows of a data file a delete file leaves, as the ranges between the
//! deleted rows
std::string DeleteFilterQuery(const std::string &delete_path) {
	return "SELECT pos + 1 AS row_start, lead(pos) OVER (ORDER BY pos ASC) AS "
	       "row_end, NULL::BIT AS bits FROM (SELECT "
	       "-1::BIGINT AS pos UNION ALL SELECT pos FROM read_parquet(" +
	       SQLString(delete_path) + "))";
}

//! The rows of a compacted file a snapshot sees, minus those a delete file
//! removes
std::string SnapshotFilterQuery(const DLFile &file, int64_t snapshot) {
	std::string result = "SELECT file_row_number AS row_start, file_row_number + 1 AS row_end, "
	                     "NULL::BIT AS bits "
	                     "FROM read_parquet(" +
	                     SQLString(file.path) + ", file_row_number = true) WHERE _ducklake_internal_snapshot_id <= " +
	                     std::to_string(snapshot);
	if (!file.delete_path.empty()) {
		result += " AND file_row_number NOT IN (SELECT pos FROM read_parquet(" + SQLString(file.delete_path) + "))";
	}
	return result + " ORDER BY file_row_number";
}

idx_t SchemaDepth(const std::vector<DLColumn> &columns) {
	idx_t depth = 0;
	for (auto &column : columns) {
		if (!column.children.empty()) {
			depth = std::max<idx_t>(depth, 1 + SchemaDepth(column.children));
		}
	}
	return depth;
}

//! The type of a column definition of the schema option at a nesting level:
//! every level has one type
std::string SchemaEntryType(idx_t level, idx_t depth) {
	std::string result = "STRUCT(name VARCHAR, type VARCHAR, default_value VARCHAR";
	if (level < depth) {
		result += ", children MAP(INTEGER, " + SchemaEntryType(level + 1, depth) + ")";
	}
	return result + ")";
}

//! Whether a column of the expression's operator is the table column
bool IsColumnRef(TableFunction::FilterPushdownInput &input, const Expression &expr, idx_t column) {
	return expr.GetType() == ExpressionType::BOUND_COLUMN_REF && input.GetColumnIndex(expr.GetColumnIndex()) == column;
}

//! The buckets an equality or IN filter on the key's column leaves, appended to buckets, as the original folds them:
//! false for any other filter shape, a disjunction or a constant that does not fold
bool CollectBuckets(TableFunction::FilterPushdownInput &input, const BucketKey &key, const Expression &expr,
                    std::set<std::string> &buckets) {
	auto &factory = input.GetContext().GetFactory();
	switch (expr.GetType()) {
	case ExpressionType::COMPARE_EQUAL: {
		auto left = expr.GetChild(0);
		auto right = expr.GetChild(1);
		std::optional<Value> constant;
		if (IsColumnRef(input, left, key.column) && right.GetType() == ExpressionType::VALUE_CONSTANT) {
			constant = right.GetConstantValue();
		} else if (IsColumnRef(input, right, key.column) && left.GetType() == ExpressionType::VALUE_CONSTANT) {
			constant = left.GetConstantValue();
		} else {
			return false;
		}
		auto bucket = BucketPartitionValue(factory, key.definition, key.bucket_count, *constant);
		if (!bucket) {
			return false;
		}
		buckets.insert(*bucket);
		return true;
	}
	case ExpressionType::COMPARE_IN: {
		if (expr.GetChildCount() < 2 || !IsColumnRef(input, expr.GetChild(0), key.column)) {
			return false;
		}
		// a NULL in the list matches no row
		std::set<std::string> result;
		for (idx_t i = 1; i < expr.GetChildCount(); i++) {
			auto child = expr.GetChild(i);
			if (child.GetType() != ExpressionType::VALUE_CONSTANT) {
				return false;
			}
			auto constant = child.GetConstantValue();
			if (constant.IsNull()) {
				continue;
			}
			auto bucket = BucketPartitionValue(factory, key.definition, key.bucket_count, constant);
			if (!bucket) {
				return false;
			}
			result.insert(*bucket);
		}
		if (result.empty()) {
			return false;
		}
		buckets.insert(result.begin(), result.end());
		return true;
	}
	case ExpressionType::CONJUNCTION_AND: {
		bool any = false;
		for (idx_t i = 0; i < expr.GetChildCount(); i++) {
			any = CollectBuckets(input, key, expr.GetChild(i), buckets) || any;
		}
		return any;
	}
	default:
		return false;
	}
}

//! Drops the committed files of the current partition spec whose bucket no equality or IN filter of the scan can
//! match, as the original prunes them by their partition values; other keys are pruned by the file bounds
void ScanFilterPushdown(TableFunction::FilterPushdownInput &input) {
	auto &data = input.GetBindData<ScanData>();
	for (auto &key : data.bucket_keys) {
		std::set<std::string> buckets;
		bool folded = false;
		for (idx_t i = 0; i < input.GetFilterCount(); i++) {
			folded = CollectBuckets(input, key, input.GetFilter(i), buckets) || folded;
		}
		if (!folded) {
			continue;
		}
		std::vector<ScanFile> remaining;
		for (auto &file : data.files) {
			auto value = file.partition_values.find(key.key_index);
			if (value != file.partition_values.end() && (!value->second || !buckets.count(*value->second))) {
				continue;
			}
			remaining.push_back(std::move(file));
		}
		data.files = std::move(remaining);
	}
}

//! The types whose values a bucket key hashes alike, as the original groups them: a value of a file written before a
//! type change keeps its bucket only when both types are of one group
std::string BucketHashClass(const std::string &type) {
	if (type == "int8" || type == "int16" || type == "int32" || type == "int64") {
		return "decimal(18,0)";
	}
	if (type == "uint8" || type == "uint16" || type == "uint32" || type == "uint64" || type == "int128" ||
	    type == "uint128") {
		return "decimal(38,0)";
	}
	if (type.rfind("decimal(", 0) == 0) {
		auto comma = type.find(',');
		if (comma == std::string::npos) {
			return type;
		}
		auto width = std::atoi(type.substr(8, comma - 8).c_str());
		return std::string(width <= 18 ? "decimal(18," : "decimal(38,") + type.substr(comma + 1);
	}
	if (type == "float32") {
		return "float64";
	}
	return type;
}

//! Whether a time ends in a UTC offset, as in 12:00:00.5+02 or 12:00:00-04:30
bool HasUtcOffset(const std::string &text) {
	auto digits = [&](idx_t end, idx_t &start) {
		start = end;
		while (start > 0 && std::isdigit(static_cast<unsigned char>(text[start - 1]))) {
			start--;
		}
		return end - start;
	};
	auto sign = text.find_last_of("+-");
	if (sign == std::string::npos) {
		return false;
	}
	// HH(:MM)* after the sign
	idx_t group = 0;
	for (idx_t i = sign + 1; i <= text.size(); i++) {
		if (i == text.size() || text[i] == ':') {
			if (group != 2) {
				return false;
			}
			group = 0;
		} else if (std::isdigit(static_cast<unsigned char>(text[i]))) {
			group++;
		} else {
			return false;
		}
	}
	// :SS or :SS.fraction before it
	idx_t start;
	auto count = digits(sign, start);
	if (start > 0 && text[start - 1] == '.' && count > 0) {
		count = digits(start - 1, start);
	}
	return count == 2 && start > 0 && text[start - 1] == ':';
}

Value MakeSchemaMap(Factory &factory, const std::vector<DLColumn> &columns, idx_t level, idx_t depth) {
	std::vector<std::pair<Value, Value>> entries;
	for (auto &column : columns) {
		std::vector<std::pair<std::string, Value>> fields;
		fields.emplace_back("name", Value::Create(factory, varchar_t(column.name)));
		fields.emplace_back("type", Value::Create(factory, varchar_t(column.DuckDBType())));
		fields.emplace_back("default_value", column.initial_default
		                                         ? Value::Create(factory, varchar_t(*column.initial_default))
		                                         : Value::CreateNull(factory, factory.ParseType("VARCHAR")));
		if (level < depth) {
			auto children_type = "MAP(INTEGER, " + SchemaEntryType(level + 1, depth) + ")";
			fields.emplace_back("children", column.children.empty()
			                                    ? Value::CreateNull(factory, factory.ParseType(children_type))
			                                    : MakeSchemaMap(factory, column.children, level + 1, depth));
		}
		entries.emplace_back(Value::Create(factory, static_cast<int32_t>(column.id)),
		                     Value::CreateStruct(factory, fields));
	}
	return Value::CreateMap(factory, entries);
}

} // namespace

Value MakeFieldId(Factory &factory, const DLColumn &column) {
	if (column.children.empty()) {
		return Value::Create(factory, static_cast<int32_t>(column.id));
	}
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("__duckdb_field_id", Value::Create(factory, static_cast<int32_t>(column.id)));
	for (auto &child : column.children) {
		fields.emplace_back(child.name, MakeFieldId(factory, child));
	}
	return Value::CreateStruct(factory, fields);
}

TableFunction MakeScanFunction(Factory &factory) {
	auto function = TableFunction::Create(factory);
	function.SetName("ducklake_scan");
	function.SetFileReader("read_parquet",
	                       factory.ParseType(std::string("STRUCT(filename VARCHAR, row_count UBIGINT, filter_query "
	                                                     "VARCHAR, column_statistics ") +
	                                         COLUMN_STATISTICS_TYPE +
	                                         ", column_values MAP(VARCHAR, VARCHAR), field_ids "
	                                         "MAP(VARCHAR, INTEGER), replace_field_ids BOOLEAN, "
	                                         "column_statistics_exact BOOLEAN)"));
	function.SetInitGlobalCallback(ScanInitGlobal);
	function.SetExecCallback(ScanExec);
	function.SetFilterPushdownCallback(ScanFilterPushdown);
	return function;
}

Value MakeReaderSchema(Factory &factory, const std::vector<DLColumn> &columns) {
	return MakeSchemaMap(factory, columns, 0, SchemaDepth(columns));
}

bool IsBoundedType(const std::string &type) {
	// the types whose bounds read back the same on any connection: not those of a time zone
	static const std::set<std::string> bounded_types = {
	    "boolean", "int8",    "int16",   "int32",   "int64",   "int128", "uint8",     "uint16",       "uint32",
	    "uint64",  "uint128", "float32", "float64", "date",    "time",   "timestamp", "timestamp_s", "timestamp_ms",
	    "timestamp_ns"};
	return bounded_types.count(type) > 0;
}

void ColumnBound::AddFile(const std::map<std::string, std::string> *stats, int64_t record_count) {
	if (!stats) {
		state = State::UNKNOWN;
		null_known = false;
		nan_known = false;
		return;
	}
	auto nulls = stats->find("null_count");
	std::optional<int64_t> file_nulls;
	if (nulls != stats->end()) {
		try {
			file_nulls = std::stoll(nulls->second);
		} catch (std::exception &) {
		}
	}
	if (file_nulls) {
		null_count += *file_nulls;
	} else {
		null_known = false;
	}
	count += record_count;
	auto nan = stats->find("contains_nan");
	if (nan == stats->end()) {
		nan_known = false;
	} else if (nan->second == "true") {
		// the bounds leave NaN out, as ducklake_table_column_stats keeps them
		has_nan = true;
	}
	auto min = stats->find("min");
	auto max = stats->find("max");
	if (min != stats->end() && max != stats->end()) {
		if (state != State::UNKNOWN) {
			state = State::BOUNDED;
			mins.push_back(min->second);
			maxes.push_back(max->second);
			auto min_flag = stats->find("min_is_exact");
			auto max_flag = stats->find("max_is_exact");
			min_exact.push_back(min_flag == stats->end() || min_flag->second != "false");
			max_exact.push_back(max_flag == stats->end() || max_flag->second != "false");
		}
	} else if (!file_nulls || *file_nulls < record_count) {
		// a file with values but no bounds
		state = State::UNKNOWN;
	}
}

std::string ColumnBound::BoundSQL(const char *function, const std::vector<std::string> &values,
                                  const std::string &type) {
	std::string list = "[";
	for (idx_t i = 0; i < values.size(); i++) {
		list += std::string(i == 0 ? "" : ", ") + "TRY_CAST(" + SQLString(values[i]) + " AS " + type + ")";
	}
	list += "]";
	// a value that does not read back as the type leaves the bound unknown, instead of narrowing it
	return "CASE WHEN list_count(" + list + ") = " + std::to_string(values.size()) + " THEN " + function + "(" +
	       list + ") END";
}

std::string ColumnBound::ExactSQL(const std::string &bound, const std::vector<std::string> &values,
                                  const std::vector<bool> &exact, const std::string &type) {
	std::string rows;
	for (idx_t i = 0; i < values.size(); i++) {
		rows += std::string(i == 0 ? "" : ", ") + "(TRY_CAST(" + SQLString(values[i]) + " AS " + type + "), " +
		        (i < exact.size() && !exact[i] ? "false" : "true") + ")";
	}
	return "(SELECT bool_and(e) FROM (VALUES " + rows + ") t(v, e) WHERE v = " + bound + ")";
}

//! The statistics of the table for the scan: for each top-level column, a bound across its files. The committed
//! files are described by ducklake_table_column_stats, as in the original; the files of the transaction by their
//! own statistics. A column without statistics for some of its rows has none.
static std::map<std::string, std::map<std::string, std::string>>
TableStatistics(DuckLakeTransaction &transaction, Context &context, int64_t table_id,
                const std::vector<DLColumn> &columns, const std::vector<ScanFile> &files) {
	static constexpr idx_t MAX_FILES = 10000;
	std::map<std::string, std::map<std::string, std::string>> result;
	if (files.empty() || files.size() > MAX_FILES) {
		return result;
	}
	bool has_committed = false;
	for (auto &file : files) {
		has_committed = has_committed || !file.local;
	}
	// column id -> contains_null, min_value, max_value, contains_nan of the committed rows
	struct CommittedStats {
		std::optional<bool> contains_null;
		std::optional<std::string> min;
		std::optional<std::string> max;
		std::optional<bool> contains_nan;
	};
	std::map<int64_t, CommittedStats> committed;
	if (has_committed) {
		for (auto &row : transaction.Query(context, "SELECT column_id, contains_null, min_value, max_value, "
		                                            "contains_nan FROM "
		                                            "{METADATA_CATALOG}.ducklake_table_column_stats WHERE table_id = " +
		                                                std::to_string(table_id))) {
			auto &entry = committed[GetInt(row[0])];
			if (!row[1].IsNull()) {
				entry.contains_null = row[1].ToText() == "true";
			}
			if (!row[2].IsNull()) {
				entry.min = row[2].ToText();
			}
			if (!row[3].IsNull()) {
				entry.max = row[3].ToText();
			}
			if (!row[4].IsNull()) {
				entry.contains_nan = row[4].ToText() == "true";
			}
		}
	}
	std::string select;
	std::vector<std::string> bounded;
	for (auto &column : columns) {
		if (!column.children.empty()) {
			continue;
		}
		auto key = SQLIdentifier(column.name);
		// NaN sorts above every other value and the bounds leave it out: the max of a column with NaN is NaN
		auto is_float = column.type == "float32" || column.type == "float64";
		ColumnBound bound;
		bool committed_nulls = false;
		if (has_committed) {
			auto row = committed.find(column.id);
			if (row == committed.end()) {
				continue;
			}
			auto &entry = row->second;
			if (!entry.contains_null) {
				bound.null_known = false;
			} else {
				committed_nulls = *entry.contains_null;
			}
			if (is_float && entry.contains_nan.value_or(false) && entry.min) {
				bound.state = ColumnBound::State::BOUNDED;
				bound.mins.push_back(*entry.min);
				bound.maxes.push_back("nan");
			} else if (!entry.min || !entry.max) {
				bound.state = ColumnBound::State::UNKNOWN;
			} else {
				bound.state = ColumnBound::State::BOUNDED;
				bound.mins.push_back(*entry.min);
				bound.maxes.push_back(*entry.max);
			}
		}
		bool described = true;
		for (auto &file : files) {
			if (!file.local) {
				continue;
			}
			auto stats = file.column_statistics.find(key);
			if (stats == file.column_statistics.end()) {
				described = false;
				break;
			}
			auto rows = stats->second.find("count");
			int64_t record_count = 0;
			if (rows != stats->second.end()) {
				try {
					record_count = std::stoll(rows->second);
				} catch (std::exception &) {
				}
			}
			auto nan = stats->second.find("contains_nan");
			if (nan != stats->second.end() && stats->second.count("min")) {
				auto file_stats = stats->second;
				file_stats.erase("contains_nan");
				file_stats["max"] = "nan";
				bound.AddFile(&file_stats, record_count);
			} else {
				bound.AddFile(&stats->second, record_count);
			}
		}
		if (!described) {
			continue;
		}
		if (bound.null_known) {
			auto &stats = result[key];
			if (has_committed) {
				// the committed rows tell only whether they hold a NULL
				if (!committed_nulls && bound.null_count == 0) {
					stats["null_count"] = "0";
				}
			} else {
				stats["null_count"] = std::to_string(bound.null_count);
				stats["count"] = std::to_string(bound.count);
			}
			if (stats.empty()) {
				result.erase(key);
			}
		}
		if (bound.state != ColumnBound::State::BOUNDED || !IsBoundedType(column.type)) {
			continue;
		}
		select += std::string(select.empty() ? "" : ", ") + "(" +
		          ColumnBound::BoundSQL("list_min", bound.mins, column.DuckDBType()) + ")::VARCHAR, (" +
		          ColumnBound::BoundSQL("list_max", bound.maxes, column.DuckDBType()) + ")::VARCHAR";
		bounded.push_back(key);
	}
	if (bounded.empty()) {
		return result;
	}
	auto rows = transaction.Query(context, "SELECT " + select);
	if (rows.size() != 1) {
		return result;
	}
	for (idx_t i = 0; i < bounded.size(); i++) {
		auto &min = rows[0][2 * i];
		auto &max = rows[0][2 * i + 1];
		if (!min.IsNull() && !max.IsNull()) {
			result[bounded[i]]["min"] = min.ToText();
			result[bounded[i]]["max"] = max.ToText();
		}
	}
	return result;
}

void DuckLakeTable::BindScan(ScanBindInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	ScanData data;
	idx_t cardinality = 0;
	bool exact = true;
	auto paths = LeafColumnPaths(state->columns);
	std::set<int64_t> boolean_columns;
	std::set<int64_t> double_columns;
	std::set<int64_t> float_columns;
	std::set<int64_t> time_zone_columns;
	std::vector<const DLColumn *> stack;
	for (auto &column : state->columns) {
		stack.push_back(&column);
	}
	while (!stack.empty()) {
		auto column = stack.back();
		stack.pop_back();
		if (column->type == "boolean") {
			boolean_columns.insert(column->id);
		}
		if (column->type == "float64") {
			double_columns.insert(column->id);
		}
		if (column->type == "float32" || column->type == "float64") {
			float_columns.insert(column->id);
		}
		if (column->type == "timestamptz" || column->type == "timestamptz_ns") {
			time_zone_columns.insert(column->id);
		}
		for (auto &child : column->children) {
			stack.push_back(&child);
		}
	}
	int64_t local_row_id = TRANSACTION_LOCAL_ROW_ID_START;
	data.row_id = !HasColumnNamed(state->columns, "rowid");
	data.snapshot_id = !HasColumnNamed(state->columns, "snapshot_id");
	auto row_id = data.row_id;
	auto snapshot_id = data.snapshot_id;
	// the bucket keys of the committed spec, with the partition values of the files written with it
	std::map<int64_t, std::map<idx_t, std::optional<std::string>>> partition_values;
	// a column the transaction altered may hash its values otherwise than the committed files did
	if (!state->partition_changed && !state->schema_version_changed && state->partition_id >= 0) {
		for (idx_t i = 0; i < state->partition.size(); i++) {
			auto &field = state->partition[i];
			auto column = std::find_if(state->columns.begin(), state->columns.end(),
			                           [&](const DLColumn &c) { return c.id == field.column_id; });
			if (field.transform.rfind("bucket(", 0) != 0 || column == state->columns.end()) {
				continue;
			}
			BucketKey key;
			key.column = static_cast<idx_t>(column - state->columns.begin());
			key.key_index = i;
			key.definition = *column;
			try {
				key.bucket_count = static_cast<idx_t>(std::stoll(field.transform.substr(7)));
			} catch (std::exception &) {
				continue;
			}
			data.bucket_keys.push_back(std::move(key));
		}
		if (!data.bucket_keys.empty()) {
			// a key whose column had a type that hashes its values otherwise is not folded
			std::string column_ids;
			for (auto &key : data.bucket_keys) {
				column_ids += (column_ids.empty() ? "" : ", ") + std::to_string(key.definition.id);
			}
			std::set<int64_t> rehashed;
			for (auto &row :
			     transaction.Query(context, "SELECT DISTINCT column_id, column_type FROM "
			                                "{METADATA_CATALOG}.ducklake_column WHERE table_id = " +
			                                    std::to_string(state->id) + " AND column_id IN (" + column_ids +
			                                    ") AND begin_snapshot <= " + std::to_string(state->snapshot))) {
				auto column_id = GetInt(row[0]);
				for (auto &key : data.bucket_keys) {
					if (key.definition.id == column_id &&
					    BucketHashClass(GetText(row[1])) != BucketHashClass(key.definition.type)) {
						rehashed.insert(column_id);
					}
				}
			}
			std::vector<BucketKey> keys;
			for (auto &key : data.bucket_keys) {
				if (!rehashed.count(key.definition.id)) {
					keys.push_back(std::move(key));
				}
			}
			data.bucket_keys = std::move(keys);
		}
		if (!data.bucket_keys.empty()) {
			std::string key_indexes;
			for (auto &key : data.bucket_keys) {
				key_indexes += (key_indexes.empty() ? "" : ", ") + std::to_string(key.key_index);
			}
			for (auto &row : transaction.Query(
			         context, "SELECT data_file_id, partition_key_index, partition_value FROM "
			                  "{METADATA_CATALOG}.ducklake_file_partition_value WHERE table_id = " +
			                      std::to_string(state->id) + " AND partition_key_index IN (" + key_indexes + ")")) {
				auto &values = partition_values[GetInt(row[0])];
				values[static_cast<idx_t>(GetInt(row[1]))] =
				    row[2].IsNull() ? std::nullopt : std::optional<std::string>(GetText(row[2]));
			}
		}
	}
	for (auto &file : transaction.GetFiles(context, *state)) {
		ScanFile scan_file;
		scan_file.path = file.path;
		if (file.id >= 0 && file.inlined_table.empty() && file.partition_id == state->partition_id) {
			auto values = partition_values.find(file.id);
			if (values != partition_values.end()) {
				scan_file.partition_values = values->second;
			}
		}
		scan_file.local = file.id < 0 && file.inlined_table.empty();
		if (!file.inlined_table.empty()) {
			// committed inlined rows hold their row ids and snapshots
		} else if (file.id < 0) {
			scan_file.row_id_start = local_row_id;
			local_row_id += file.record_count;
		} else {
			if (file.has_row_id_start) {
				scan_file.row_id_start = file.row_id_start;
			}
			scan_file.snapshot_id = file.begin_snapshot;
		}
		std::optional<std::map<std::string, std::string>> hive_partitions;
		for (auto &entry : file.name_map) {
			if (entry.first.size() == 2 && entry.first[0] == HIVE_NAME_MAP_MARKER) {
				auto column = std::find_if(state->columns.begin(), state->columns.end(),
				                           [&](const DLColumn &c) { return c.id == entry.second; });
				if (column == state->columns.end()) {
					continue;
				}
				if (!hive_partitions) {
					hive_partitions = ParseHivePartitions(file.path);
				}
				auto &key = entry.first[1];
				auto value = hive_partitions->find(key);
				if (value == hive_partitions->end()) {
					throw InvalidInputException("Column \"" + key +
					                            "\" should have been read from hive partitions - but it was not "
					                            "found in filename \"" +
					                            file.path + "\"");
				}
				scan_file.hive_values[column->name] = HivePartitionValue(value->second, column->type == "varchar");
				continue;
			}
			std::string path;
			for (auto &component : entry.first) {
				path += (path.empty() ? "" : ".") + SQLIdentifier(component);
			}
			scan_file.field_ids[path] = entry.second;
		}
		// the bounds of the file let the reader skip it, as the original prunes
		// files
		bool widened = false;
		auto file_statistics = file.inlined ? InlinedBufferStatistics(file.path)
		                                    : file.column_statistics;
		for (auto &column : file_statistics) {
			auto path = paths.find(column.first);
			if (path == paths.end()) {
				continue;
			}
			// a truncated bound still prunes, but does not answer MIN and MAX
			for (auto flag : {"min_is_exact", "max_is_exact"}) {
				auto entry = column.second.find(flag);
				if (entry != column.second.end() && entry->second == "false") {
					widened = true;
				}
			}
			auto &stats = scan_file.column_statistics[path->second];
			for (auto &stat : column.second) {
				if (stat.first == "contains_nan") {
					// the bounds leave NaN out: the reader still reads the file for a filter NaN matches
					if (stat.second == "true") {
						stats[stat.first] = stat.second;
					}
				} else if (stat.first == "min" || stat.first == "max" || stat.first == "null_count") {
					auto value = stat.second;
					// the writer reports the bounds of a boolean as 0 and 1
					if (stat.first != "null_count" && boolean_columns.count(column.first) &&
					    (value == "0" || value == "1")) {
						value = value == "1" ? "true" : "false";
					}
					if (stat.first != "null_count" && double_columns.count(column.first)) {
						// a file written while the column was a FLOAT has bounds that do not read back exactly as
						// DOUBLE: widen them by the precision of a FLOAT
						try {
							auto bound = std::stod(value);
							if (std::isfinite(bound)) {
								bound += (stat.first == "min" ? -1 : 1) * std::max(std::fabs(bound) * 1e-6, 1e-30);
								char text[64];
								snprintf(text, sizeof(text), "%.17g", bound);
								value = text;
								widened = true;
							}
						} catch (std::exception &) {
						}
					}
					stats[stat.first] = value;
				}
			}
			if (time_zone_columns.count(column.first)) {
				// as the original, a bound without a UTC offset was written before the column had a time zone: local
				// times change order across daylight saving transitions, so it does not bound the values
				for (auto bound : {"min", "max"}) {
					auto entry = stats.find(bound);
					if (entry != stats.end() && !HasUtcOffset(entry->second)) {
						stats.erase(entry);
						widened = true;
					}
				}
			}
			if (float_columns.count(column.first) && !column.second.count("contains_nan") &&
			    (stats.count("min") || stats.count("max"))) {
				// as the original, a file that does not say whether it holds NaN, e.g. an added one, may hold one;
				// its max then does not answer MAX
				stats["contains_nan"] = "true";
				widened = true;
			}
			if (stats.empty()) {
				scan_file.column_statistics.erase(path->second);
			} else if (stats.count("null_count")) {
				// with the row count, the null count tells a file of only NULLs
				stats["count"] = std::to_string(file.record_count);
			}
		}
		auto row_count = file.record_count - file.delete_count;
		if (file.partial_max >= 0 && file.partial_max > state->snapshot) {
			scan_file.filter_query = SnapshotFilterQuery(file, state->snapshot);
			exact = false;
		} else {
			scan_file.row_count = row_count;
			if (!file.delete_path.empty()) {
				scan_file.filter_query = DeleteFilterQuery(file.delete_path);
			}
		}
		// the bounds of a data file that every row of it is read from are attained: they answer MIN and MAX
		scan_file.column_statistics_exact = !file.inlined && file.delete_path.empty() && !scan_file.filter_query &&
		                                    !widened && !scan_file.column_statistics.empty();
		cardinality += static_cast<idx_t>(row_count);
		data.files.push_back(std::move(scan_file));
	}
	auto table_statistics = TableStatistics(transaction, context, state->id, state->columns, data.files);
	if (!table_statistics.empty()) {
		auto &stats_factory = context.GetFactory();
		std::vector<std::pair<Value, Value>> columns;
		for (auto &column : table_statistics) {
			std::vector<std::pair<Value, Value>> stats;
			for (auto &stat : column.second) {
				stats.emplace_back(Value::Create(stats_factory, varchar_t(stat.first)),
				                   Value::Create(stats_factory, varchar_t(stat.second)));
			}
			columns.emplace_back(Value::Create(stats_factory, varchar_t(column.first)),
			                     Value::CreateMap(stats_factory, stats));
		}
		input.SetReaderOption("column_statistics", Value::CreateMap(stats_factory, columns));
	}
	input.SetBindData<ScanData>(std::move(data));
	input.SetCardinality(cardinality, exact);
	auto &factory = context.GetFactory();
	input.SetReaderOption("schema", MakeReaderSchema(factory, state->columns));
	// the row id of a row is that of the first row of its file plus its position, and its snapshot that of the
	// file, unless the file stores them, as a compacted one does
	auto computed = [&](bool add_file_row_number, int64_t field_id) {
		std::vector<std::pair<std::string, Value>> fields;
		fields.emplace_back("add_file_row_number", Value::Create(factory, add_file_row_number));
		fields.emplace_back("file_field_id", Value::Create(factory, static_cast<int32_t>(field_id)));
		return Value::CreateStruct(factory, fields);
	};
	std::vector<std::pair<Value, Value>> computed_columns;
	if (row_id) {
		computed_columns.emplace_back(Value::Create(factory, varchar_t("rowid")), computed(true, ROW_ID_FIELD_ID));
	}
	if (snapshot_id) {
		computed_columns.emplace_back(Value::Create(factory, varchar_t("snapshot_id")),
		                              computed(false, SNAPSHOT_ID_FIELD_ID));
	}
	if (!computed_columns.empty()) {
		input.SetReaderOption("computed_virtual_columns", Value::CreateMap(factory, computed_columns));
	}
}

//===--------------------------------------------------------------------===//
// Writes
//===--------------------------------------------------------------------===//
void CreateDirectories(Context &context, const std::string &path) {
	if (path.find("://") != std::string::npos) {
		return;
	}
	auto fs = context.GetFileSystem();
	for (size_t pos = path.find('/', 1); pos != std::string::npos; pos = path.find('/', pos + 1)) {
		auto directory = path.substr(0, pos);
		if (!fs.Stat(directory)) {
			fs.CreateDirectory(directory);
		}
	}
}

void RemoveWrittenFile(Context &context, const std::string &path) {
	if (path.empty() || IsInlinedPath(path)) {
		return;
	}
	try {
		context.GetFileSystem().Remove(path);
	} catch (...) {
		// a file that cannot be removed is left behind, as the original leaves it
	}
}

std::optional<std::string> GetTableOption(DuckLakeTransaction &transaction, Context &context, const std::string &key,
                                          int64_t schema_id, int64_t table_id,
                                          const std::map<std::string, std::optional<std::string>> *pending) {
	if (pending) {
		auto entry = pending->find(key);
		if (entry != pending->end()) {
			if (entry->second) {
				return entry->second;
			}
			// reset: the option of the schema or the global one
			table_id = -1;
		}
	}
	auto rows = transaction.Query(
	    context, "SELECT value FROM {METADATA_CATALOG}.ducklake_metadata WHERE key = " + SQLString(key) +
	                 " AND (scope IS NULL OR (scope = 'schema' AND scope_id = " + std::to_string(schema_id) +
	                 ") OR (scope = 'table' AND scope_id = " + std::to_string(table_id) +
	                 ")) ORDER BY CASE WHEN scope = 'table' THEN 0 WHEN scope = 'schema' "
	                 "THEN 1 ELSE 2 END LIMIT 1");
	if (rows.empty() || rows[0][0].IsNull()) {
		return std::nullopt;
	}
	return GetText(rows[0][0]);
}

void PlanParquetWrite(ModifyPlanInput &input, Context &context, DuckLakeTransaction &transaction,
                      const std::string &directory, const std::vector<DLColumn> &columns, int64_t schema_id,
                      int64_t table_id, const DLWriteLayout &layout) {
	auto &factory = context.GetFactory();
	CreateDirectories(context, directory);
	input.WriteFiles("parquet", directory);
	// with a computed partition key, a column named like a key is written under
	// another name: files are read by field id
	std::set<std::string> key_names;
	bool all_identity = true;
	for (auto &field : layout.partition) {
		all_identity = all_identity && field.transform == "identity";
	}
	if (!all_identity) {
		auto partition_names = PartitionKeyNames(layout.partition, columns);
		for (idx_t i = 0; i < partition_names.size(); i++) {
			auto &field = layout.partition[i];
			auto source = std::find_if(columns.begin(), columns.end(),
			                           [&](const DLColumn &column) { return column.id == field.column_id; });
			// an identity key named like its column is that column
			if (field.transform != "identity" || source == columns.end() ||
			    Lower(source->name) != Lower(partition_names[i])) {
				key_names.insert(Lower(partition_names[i]));
			}
		}
	}
	auto write_name = [&](const DLColumn &column) {
		return key_names.count(Lower(column.name)) ? RenamedColumnPrefix() + std::to_string(column.id) : column.name;
	};
	std::vector<std::pair<std::string, Value>> field_ids;
	for (auto &column : columns) {
		field_ids.emplace_back(write_name(column), MakeFieldId(factory, column));
	}
	auto option = [&](const char *key) {
		return GetTableOption(transaction, context, key, schema_id, table_id, layout.pending_options);
	};
	auto integer = [&](const std::string &text) {
		return Value::Create(factory, static_cast<int64_t>(std::stoll(text)));
	};
	input.SetWriteOption("FIELD_IDS", Value::CreateStruct(factory, field_ids));
	input.SetWriteOption("FILENAME_PATTERN", Value::Create(factory, varchar_t("ducklake-{uuid}")));
	auto target_file_size = option("target_file_size");
	input.SetWriteOption("FILE_SIZE_BYTES", target_file_size ? integer(*target_file_size)
	                                                         : Value::Create(factory, static_cast<int64_t>(512) << 20));
	input.SetWriteOption("OVERWRITE_OR_IGNORE", Value::Create(factory, true));
	auto codec = option("parquet_compression");
	if (codec) {
		input.SetWriteOption("COMPRESSION", Value::Create(factory, varchar_t(*codec)));
		if (*codec == "zstd") {
			if (auto level = option("parquet_compression_level")) {
				input.SetWriteOption("COMPRESSION_LEVEL", integer(*level));
			}
		}
	}
	if (auto version = option("parquet_version")) {
		input.SetWriteOption("PARQUET_VERSION", Value::Create(factory, varchar_t(*version)));
	}
	if (auto size = option("parquet_row_group_size")) {
		input.SetWriteOption("ROW_GROUP_SIZE", integer(*size));
	}
	if (auto size = option("parquet_row_group_size_bytes")) {
		input.SetWriteOption("ROW_GROUP_SIZE_BYTES", integer(*size));
	}
	if (auto per_thread = option("per_thread_output")) {
		input.SetWriteOption("PER_THREAD_OUTPUT", Value::Create(factory, *per_thread == "true"));
	}
	if (!layout.partition.empty()) {
		// the files of each partition go to a directory of their own, e.g.
		// part_key=1/
		auto names = PartitionKeyNames(layout.partition, columns);
		bool any_identity = false;
		for (auto &field : layout.partition) {
			any_identity = any_identity || field.transform == "identity";
		}
		if (!all_identity) {
			for (auto &column : columns) {
				input.AddWriteColumn(write_name(column), SQLIdentifier(column.name));
			}
		}
		for (idx_t i = 0; i < layout.partition.size(); i++) {
			auto &field = layout.partition[i];
			bool renamed_identity = field.transform == "identity" && !all_identity;
			if (renamed_identity) {
				auto source = std::find_if(columns.begin(), columns.end(),
				                           [&](const DLColumn &column) { return column.id == field.column_id; });
				renamed_identity = source != columns.end() && Lower(source->name) != Lower(names[i]);
			}
			if (field.transform != "identity" || renamed_identity) {
				const DLColumn *source = nullptr;
				for (auto &column : columns) {
					if (column.id == field.column_id) {
						source = &column;
					}
				}
				if (!source) {
					throw InvalidInputException("Partitioned column not found");
				}
				input.AddWriteColumn(names[i], PartitionKeyExpression(field, *source));
			}
			input.SetWriteOption("PARTITION_BY", Value::Create(factory, varchar_t(names[i])));
		}
		// identity keys are columns of the table, which the files keep; the
		// computed ones are not
		input.SetWriteOption("WRITE_PARTITION_COLUMNS", Value::Create(factory, any_identity));
		auto hive = option("hive_file_pattern");
		if (hive && *hive == "false") {
			input.SetWriteOption("HIVE_FILE_PATTERN", Value::Create(factory, false));
		}
	}
	if (!layout.sort.empty()) {
		auto sort_on_insert = option("sort_on_insert");
		if (!sort_on_insert || *sort_on_insert != "false") {
			input.SetOrderBy(SortOrderBy(layout.sort));
		}
	}
}

DLWriteLayout GetWriteLayout(const DLTableState &table) {
	DLWriteLayout layout;
	layout.partition = table.partition;
	layout.partition_id = table.WritePartitionId();
	layout.sort = table.sort;
	layout.pending_options = &table.pending_options;
	return layout;
}

void DuckLakeTable::PlanModification(ModifyPlanInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("INSERT");
	PlanParquetWrite(input, context, transaction, state->path, state->columns, state->schema->id, state->id,
	                 GetWriteLayout(*state));
	auto limit = GetInliningLimit(transaction, context, state->name, state->columns, state->schema->id, state->id,
	                              &state->pending_options, true);
	if (limit > 0) {
		input.SetInlineRowLimit(limit);
	}
}

namespace {

class DuckLakeInsert final : public VirtualTableModification {
public:
	DuckLakeInsert(DuckLakeTransaction &transaction, std::shared_ptr<DLTableState> state)
	    : transaction(transaction), state(std::move(state)) {
	}

	void Sink(SinkInput &input) override {
		if (input.HoldsRows()) {
			// an insert within the inlining limit: its rows go to the metadata
			auto chunk = input.GetChunk();
			if (!held) {
				auto &factory = input.GetContext().GetFactory();
				std::vector<LogicalType> types;
				for (auto &column : state->columns) {
					types.push_back(factory.ParseType(column.DuckDBType()));
				}
				held.emplace(factory, types);
			}
			held->Append(chunk);
			row_count += chunk.GetRowCount();
			return;
		}
		std::vector<std::string> key_names;
		if (!state->partition.empty()) {
			key_names = PartitionKeyNames(state->partition, state->columns);
		}
		for (auto &written : input.GetWrittenFiles()) {
			DLFile file;
			file.path = written.path;
			file.record_count = static_cast<int64_t>(written.row_count);
			file.file_size = static_cast<int64_t>(written.file_size);
			file.footer_size = static_cast<int64_t>(written.footer_size);
			file.column_statistics = StatisticsByColumnId(state->columns, written.column_statistics);
			auto row_groups = written.extra_info.find("row_group_count");
			if (row_groups != written.extra_info.end() && !row_groups->second.IsNull()) {
				file.row_group_count = GetInt(row_groups->second, -1);
			}
			for (auto &column : file.column_statistics) {
				auto values = column.second.find("num_values");
				if (file.record_count > 0 && values != column.second.end() && values->second == "0") {
					// the writer only counts the values of columns it collects statistics
					// for
					column.second.erase(values);
					column.second.erase("null_count");
				}
			}
			if (!key_names.empty()) {
				file.partition_id = state->WritePartitionId();
				for (auto &name : key_names) {
					auto entry = written.partition_keys.find(name);
					if (entry == written.partition_keys.end() || entry->second == "NULL") {
						file.partition_values.emplace_back();
					} else {
						file.partition_values.emplace_back(entry->second);
					}
				}
			}
			row_count += written.row_count;
			if (written.row_count > 0) {
				files.push_back(std::move(file));
			}
		}
	}

	void Finalize(FinalizeInput &input) override {
		if (held && held->GetRowCount() > 0) {
			AddInlinedRows(transaction, input.GetContext(), *state, "SELECT * FROM __ducklake_inlined_rows", false,
			               &*held);
		}
		std::lock_guard<std::mutex> guard(transaction.lock);
		transaction.NoteWrittenFiles(files);
		state->new_files.insert(state->new_files.end(), files.begin(), files.end());
		input.SetRowCount(row_count);
	}

	DuckLakeTransaction &transaction;
	std::shared_ptr<DLTableState> state;
	std::vector<DLFile> files;
	//! The rows of an insert within the inlining limit
	std::optional<ColumnDataCollection> held;
	idx_t row_count = 0;
};

//! Writes the delete files of the rows deleted from data files, merged with the
//! rows deleted before
idx_t WriteDeletes(DuckLakeTransaction &transaction, Context &context, DLTableState &state,
                   const std::map<std::string, std::vector<int64_t>> &deleted) {
	std::map<std::string, DLFile> files;
	for (auto &file : transaction.GetFiles(context, state)) {
		files[file.path] = file;
	}
	idx_t row_count = 0;
	for (auto &entry : deleted) {
		auto file = files.find(entry.first);
		if (file == files.end()) {
			throw InvalidInputException("DuckLake cannot delete from the unknown file " + entry.first);
		}
		if (file->second.inlined) {
			row_count += DeleteInlinedRows(transaction, context, state, file->second, entry.second);
			std::lock_guard<std::mutex> guard(transaction.lock);
			state.deleted_from = true;
			continue;
		}
		std::string positions = "[";
		for (idx_t i = 0; i < entry.second.size(); i++) {
			positions += (i == 0 ? "" : ",") + std::to_string(entry.second[i]);
		}
		positions += "]";
		std::string source = "SELECT unnest(" + positions + "::BIGINT[]) AS pos";
		if (!file->second.delete_path.empty()) {
			source += " UNION SELECT pos FROM read_parquet(" + SQLString(file->second.delete_path) + ")";
		}
		DLNewDelete delete_file;
		auto &data_file = file->second;
		// a delete file this transaction wrote before, which the new one replaces
		std::string replaced_delete;
		{
			std::lock_guard<std::mutex> guard(transaction.lock);
			auto previous = state.new_deletes.find(entry.first);
			if (previous != state.new_deletes.end()) {
				replaced_delete = previous->second.path;
			}
		}
		if (data_file.id < 0 &&
		    static_cast<int64_t>(entry.second.size()) + data_file.delete_count >= data_file.record_count) {
			// every row of a file the transaction wrote is deleted: the file and its delete file go away
			row_count += entry.second.size();
			std::lock_guard<std::mutex> guard(transaction.lock);
			if (!data_file.external) {
				state.obsolete_files.push_back(data_file.path);
			}
			if (!replaced_delete.empty()) {
				state.obsolete_files.push_back(replaced_delete);
			}
			state.new_deletes.erase(entry.first);
			for (auto it = state.new_files.begin(); it != state.new_files.end(); ++it) {
				if (it->path == entry.first) {
					state.new_files.erase(it);
					break;
				}
			}
			state.deleted_from = true;
			continue;
		}
		if (data_file.id >= 0 &&
		    static_cast<int64_t>(entry.second.size()) + data_file.delete_count >= data_file.record_count) {
			// every row of the file is deleted: the commit ends the file instead of
			// writing a delete file
			delete_file.delete_count = data_file.record_count;
			row_count += entry.second.size();
			std::lock_guard<std::mutex> guard(transaction.lock);
			if (!replaced_delete.empty()) {
				state.obsolete_files.push_back(replaced_delete);
			}
			transaction.NoteWrittenFile(delete_file.path);
			state.new_deletes[entry.first] = delete_file;
			state.deleted_from = true;
			continue;
		}
		delete_file.path = state.path + "ducklake-" + GenerateUUID() + "-delete.parquet";
		auto rows = transaction.Query(context, "COPY (SELECT " + SQLString(entry.first) + " AS file_path, pos FROM (" +
		                                           source + ") ORDER BY pos ASC) TO " + SQLString(delete_file.path) +
		                                           " (FORMAT parquet, RETURN_STATS)");
		if (rows.size() != 1) {
			throw InvalidInputException("DuckLake failed to write the delete file " + delete_file.path);
		}
		delete_file.delete_count = GetInt(rows[0][1], 0);
		delete_file.file_size = GetInt(rows[0][2], 0);
		delete_file.footer_size = GetInt(rows[0][3], 0);
		if (rows[0].size() > 6 && !rows[0][6].IsNull()) {
			// the extra_info map of RETURN_STATS, e.g. {row_group_count=1}
			auto text = rows[0][6].ToText();
			auto key = text.find("row_group_count=");
			if (key != std::string::npos) {
				try {
					delete_file.row_group_count = std::stoll(text.substr(key + 16));
				} catch (std::exception &) {
				}
			}
		}
		row_count += entry.second.size();
		std::lock_guard<std::mutex> guard(transaction.lock);
		if (!replaced_delete.empty()) {
			state.obsolete_files.push_back(replaced_delete);
		}
		transaction.NoteWrittenFile(delete_file.path);
		state.new_deletes[entry.first] = delete_file;
		state.deleted_from = true;
	}
	return row_count;
}

class DuckLakeDelete final : public VirtualTableModification {
public:
	DuckLakeDelete(DuckLakeTransaction &transaction, std::shared_ptr<DLTableState> state)
	    : transaction(transaction), state(std::move(state)) {
	}

	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		auto filenames = chunk.GetVector(0);
		auto positions = chunk.GetVector(1);
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			deleted[filenames.GetValue(row).ToText()].push_back(GetInt(positions.GetValue(row)));
		}
	}

	void Finalize(FinalizeInput &input) override {
		input.SetRowCount(WriteDeletes(transaction, input.GetContext(), *state, deleted));
	}

	DuckLakeTransaction &transaction;
	std::shared_ptr<DLTableState> state;
	std::map<std::string, std::vector<int64_t>> deleted;
};

//! An update: deletes the rows it changes, and writes them anew with the values
//! assigned
class DuckLakeUpdate final : public VirtualTableModification {
public:
	DuckLakeUpdate(DuckLakeTransaction &transaction, std::shared_ptr<DLTableState> state, std::vector<idx_t> assigned)
	    : transaction(transaction), state(std::move(state)), assigned(std::move(assigned)) {
	}

	void Sink(SinkInput &input) override {
		auto chunk = input.GetChunk();
		auto count = assigned.size();
		std::vector<Vector> vectors;
		for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
			vectors.push_back(chunk.GetVector(i));
		}
		for (idx_t row = 0; row < chunk.GetRowCount(); row++) {
			auto &file = rows[vectors[count].GetValue(row).ToText()];
			auto position = GetInt(vectors[count + 1].GetValue(row));
			std::string values = "(" + std::to_string(position);
			for (idx_t i = 0; i < count; i++) {
				values += ", " + vectors[i].GetValue(row).ToSQLString();
			}
			file.first.push_back(position);
			file.second.push_back(values + ")");
		}
	}

	void Finalize(FinalizeInput &input) override {
		auto &context = input.GetContext();
		auto &factory = context.GetFactory();
		// the updated rows keep their row ids
		auto read_columns = state->columns;
		DLColumn row_id;
		row_id.id = ROW_ID_FIELD_ID;
		row_id.name = ROW_ID_COLUMN;
		row_id.type = "int64";
		read_columns.push_back(row_id);
		auto schema = MakeReaderSchema(factory, read_columns).ToSQLString();
		std::vector<std::pair<std::string, Value>> field_ids;
		for (auto &column : state->columns) {
			field_ids.emplace_back(column.name, MakeFieldId(factory, column));
		}
		field_ids.emplace_back(ROW_ID_COLUMN, Value::Create(factory, static_cast<int32_t>(ROW_ID_FIELD_ID)));
		// a row the transaction inserted gets its row id at commit, as the original does
		std::map<std::string, std::string> row_id_starts;
		for (auto &file : transaction.GetFiles(context, *state)) {
			row_id_starts[file.path] =
			    file.id < 0 || !file.has_row_id_start ? std::string("NULL::BIGINT") : std::to_string(file.row_id_start);
		}
		auto field_id_option = Value::CreateStruct(factory, field_ids).ToSQLString();
		std::string columns;
		std::string aliases = "pos";
		for (idx_t i = 0; i < assigned.size(); i++) {
			aliases += ", v" + std::to_string(i);
		}
		for (idx_t c = 0; c < state->columns.size(); c++) {
			auto &column = state->columns[c];
			std::string expression = "r." + SQLIdentifier(column.name);
			for (idx_t i = 0; i < assigned.size(); i++) {
				if (assigned[i] == c) {
					expression = "u.v" + std::to_string(i) + "::" + column.DuckDBType();
				}
			}
			columns += (c == 0 ? "" : ", ") + expression + " AS " + SQLIdentifier(column.name);
		}
		CreateDirectories(context, state->path);
		std::map<std::string, std::vector<int64_t>> deleted;
		std::vector<DLFile> files;
		idx_t row_count = 0;
		idx_t updated_count = 0;
		for (auto &entry : rows) {
			updated_count += entry.second.first.size();
		}
		// an update within the inlining limit inlines the rows it writes, as an insert does
		auto limit = GetInliningLimit(transaction, context, state->name, state->columns, state->schema->id, state->id,
		                              &state->pending_options, false);
		bool inline_rows = limit > 0 && updated_count <= limit;
		std::string inlined_select;
		for (auto &entry : rows) {
			std::string values;
			for (idx_t i = 0; i < entry.second.second.size(); i++) {
				values += (i == 0 ? "" : ", ") + entry.second.second[i];
			}
			auto row_ids = ", COALESCE(r." + SQLIdentifier(ROW_ID_COLUMN) + ", " + row_id_starts[entry.first] +
			               " + r.file_row_number) AS " + SQLIdentifier(ROW_ID_COLUMN);
			auto select = "SELECT " + columns + row_ids + " FROM read_parquet(" + SQLString(entry.first) +
			              ", schema = " + schema + ", file_row_number = true) r JOIN (VALUES " + values + ") u(" +
			              aliases + ") ON r.file_row_number = u.pos ORDER BY u.pos ASC";
			if (inline_rows) {
				inlined_select += (inlined_select.empty() ? "" : " UNION ALL ") + std::string("SELECT * FROM (") +
				                  select + ")";
				row_count += entry.second.first.size();
				deleted[entry.first] = entry.second.first;
				continue;
			}
			auto path = state->path + "ducklake-" + GenerateUUID() + ".parquet";
			auto result = transaction.Query(context, "COPY (" + select + ") TO " + SQLString(path) +
			                                             " (FORMAT parquet, FIELD_IDS " + field_id_option +
			                                             ", RETURN_STATS)");
			if (result.size() != 1) {
				throw InvalidInputException("DuckLake failed to write the updated rows to " + path);
			}
			DLFile file;
			file.path = path;
			file.record_count = GetInt(result[0][1], 0);
			file.file_size = GetInt(result[0][2], 0);
			file.footer_size = GetInt(result[0][3], 0);
			files.push_back(std::move(file));
			row_count += entry.second.first.size();
			deleted[entry.first] = entry.second.first;
		}
		WriteDeletes(transaction, context, *state, deleted);
		if (!inlined_select.empty()) {
			// after the deletes, which rewrite the buffer of rows the transaction inlined
			AddInlinedRows(transaction, context, *state, inlined_select, true, nullptr);
		}
		std::lock_guard<std::mutex> guard(transaction.lock);
		transaction.NoteWrittenFiles(files);
		state->new_files.insert(state->new_files.end(), files.begin(), files.end());
		input.SetRowCount(row_count);
	}

	DuckLakeTransaction &transaction;
	std::shared_ptr<DLTableState> state;
	//! The table column of each assigned column, in the order the batches hold
	//! them
	std::vector<idx_t> assigned;
	//! By data file: the positions updated, and the VALUES row of each
	std::map<std::string, std::pair<std::vector<int64_t>, std::vector<std::string>>> rows;
};

} // namespace

std::unique_ptr<VirtualTableModification> DuckLakeTable::BeginModification(ModifyBeginInput &input) {
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	switch (input.GetKind()) {
	case Modification::INSERT_ROWS:
		transaction.CheckWritable("INSERT");
		if (!input.WritesFiles()) {
			throw NotImplementedException("DuckLake writes the rows of an INSERT to files only");
		}
		return std::make_unique<DuckLakeInsert>(transaction, state);
	case Modification::DELETE_ROWS:
		transaction.CheckWritable("DELETE");
		if (input.IsReturning()) {
			throw NotImplementedException("DuckLake does not support DELETE ... RETURNING yet");
		}
		return std::make_unique<DuckLakeDelete>(transaction, state);
	case Modification::UPDATE_ROWS: {
		transaction.CheckWritable("UPDATE");
		if (input.IsReturning()) {
			throw NotImplementedException("DuckLake does not support UPDATE ... RETURNING yet");
		}
		std::vector<idx_t> assigned;
		for (idx_t i = 0; i < input.GetColumnCount(); i++) {
			assigned.push_back(input.GetColumnIndex(i));
		}
		return std::make_unique<DuckLakeUpdate>(transaction, state, std::move(assigned));
	}
	default:
		throw NotImplementedException("DuckLake does not support this modification");
	}
}

} // namespace ducklake_v2
