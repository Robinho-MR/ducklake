#include "ducklake_v2.hpp"

#include <algorithm>
#include <cctype>
#include <limits>

namespace ducklake_v2 {

//! The path of a file as stored, made absolute through the paths of its table,
//! schema and the data path
std::string FilePathSQL(const std::string &data_path, const std::string &file) {
	auto schema_path = "CASE WHEN s.path_is_relative IS DISTINCT FROM false THEN " + SQLString(data_path) +
	                   " || s.path ELSE s.path END";
	auto table_path =
	    "CASE WHEN t.path_is_relative IS DISTINCT FROM false THEN " + schema_path + " || t.path ELSE t.path END";
	return "CASE WHEN " + file + ".path_is_relative IS DISTINCT FROM false THEN " + table_path + " || " + file +
	       ".path ELSE " + file + ".path END";
}

std::string CatalogArgument(TableFunction::BindReplaceInput &input) {
	auto value = input.GetConstantArgument(0);
	if (value.IsNull()) {
		throw BinderException("Catalog cannot be NULL");
	}
	return value.ToText();
}

//! The default of a named parameter without one, telling an omitted argument from an explicit NULL
static std::optional<std::string> UnsetDefault(const std::string &type) {
	if (type == "VARCHAR") {
		return std::string(UNSET_ARGUMENT);
	}
	if (type == "BIGINT" || type == "INTEGER") {
		return std::string("-9223372036854775808");
	}
	if (type == "DOUBLE") {
		return std::string("-inf");
	}
	if (type == "TIMESTAMP" || type == "TIMESTAMPTZ") {
		return std::string("-infinity");
	}
	return std::nullopt;
}

bool IsUnsetArgument(const Value &value) {
	if (value.IsNull()) {
		return false;
	}
	auto text = value.ToText();
	return text == UNSET_ARGUMENT || text == "-9223372036854775808" || text == "-inf" || text == "-infinity";
}

void CheckNamedNotNull(const std::string &name, const Value &value) {
	if (!value.IsNull()) {
		return;
	}
	auto type = value.GetLogicalType().GetTypeId();
	std::string type_name = "value";
	switch (type) {
	case LogicalTypeId::VARCHAR:
		type_name = "string";
		break;
	case LogicalTypeId::BOOLEAN:
		type_name = "boolean";
		break;
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UBIGINT:
		type_name = "integer";
		break;
	case LogicalTypeId::DOUBLE:
		type_name = "double";
		break;
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
		type_name = "timestamp";
		break;
	default:
		return;
	}
	throw BinderException("The " + name + " option must be a non-null " + type_name + ".");
}

std::optional<std::string> NamedArgument(TableFunction::BindReplaceInput &input, const std::string &name,
                                         bool allow_null) {
	auto index = input.FindArg(name);
	if (!index) {
		return std::nullopt;
	}
	auto value = input.TryGetConstantArgument(*index);
	if (!value) {
		return std::nullopt;
	}
	if (!allow_null) {
		CheckNamedNotNull(name, *value);
	}
	if (value->IsNull() || IsUnsetArgument(*value)) {
		return std::nullopt;
	}
	return value->ToText();
}

std::string SnapshotsSQL(const std::string &snapshots) {
	// changes_made lists kind:value entries, which the result groups by kind
	return R"(
SELECT snapshot_id, snapshot_time, schema_version,
	(SELECT COALESCE(map_from_entries(list((k, v) ORDER BY o ASC)), MAP {}::MAP(VARCHAR, VARCHAR[])) FROM (
		SELECT k, min(o) AS o, list(v ORDER BY i ASC) AS v FROM (
			SELECT i, CASE split_part(e, ':', 1)
				WHEN 'created_schema' THEN 'schemas_created' WHEN 'dropped_schema' THEN 'schemas_dropped'
				WHEN 'created_table' THEN 'tables_created' WHEN 'created_view' THEN 'views_created'
				WHEN 'dropped_table' THEN 'tables_dropped' WHEN 'altered_table' THEN 'tables_altered'
				WHEN 'inserted_into_table' THEN 'tables_inserted_into'
				WHEN 'deleted_from_table' THEN 'tables_deleted_from' WHEN 'dropped_view' THEN 'views_dropped'
				WHEN 'created_scalar_macro' THEN 'scalar_macros_created'
				WHEN 'created_table_macro' THEN 'table_macros_created'
				WHEN 'dropped_scalar_macro' THEN 'scalar_macros_dropped'
				WHEN 'dropped_table_macro' THEN 'table_macros_dropped'
				ELSE split_part(e, ':', 1) END AS k,
				list_position(['created_schema', 'dropped_schema', 'created_table', 'created_view', 'created_scalar_macro',
					'created_table_macro', 'dropped_table', 'altered_table', 'inserted_into_table', 'deleted_from_table',
					'dropped_view', 'dropped_scalar_macro', 'dropped_table_macro'],
					split_part(e, ':', 1)) AS o,
				CASE WHEN split_part(e, ':', 1) LIKE '%macro' THEN substr(e, strpos(e, ':') + 1)
					ELSE replace(substr(e, strpos(e, ':') + 1), '"', '') END AS v
			FROM (SELECT unnest(string_split(changes_made, ',')) AS e, generate_subscripts(string_split(changes_made, ','), 1) AS i)
			WHERE e <> '')
		GROUP BY k)) AS changes,
	author, commit_message, commit_extra_info
FROM )" + snapshots +
	       R"( LEFT JOIN {METADATA_CATALOG}.ducklake_snapshot_changes USING (snapshot_id)
ORDER BY snapshot_id ASC)";
}

namespace {

void SnapshotsBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery(database.Format(SnapshotsSQL("{METADATA_CATALOG}.ducklake_snapshot")));
}

void CurrentSnapshotBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery(database.Format("SELECT max(snapshot_id) AS id FROM "
	                                       "{METADATA_CATALOG}.ducklake_snapshot"));
}

void TableInfoBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery(database.Format(R"(
SELECT t.table_name, t.schema_id, t.table_id, t.table_uuid,
	(SELECT count(*) FROM {METADATA_CATALOG}.ducklake_data_file d WHERE d.table_id = t.table_id AND d.end_snapshot IS NULL) AS file_count,
	(SELECT COALESCE(sum(file_size_bytes), 0)::BIGINT FROM {METADATA_CATALOG}.ducklake_data_file d WHERE d.table_id = t.table_id AND d.end_snapshot IS NULL) AS file_size_bytes,
	(SELECT count(*) FROM {METADATA_CATALOG}.ducklake_delete_file d WHERE d.table_id = t.table_id AND d.end_snapshot IS NULL) AS delete_file_count,
	(SELECT COALESCE(sum(file_size_bytes), 0)::BIGINT FROM {METADATA_CATALOG}.ducklake_delete_file d WHERE d.table_id = t.table_id AND d.end_snapshot IS NULL) AS delete_file_size_bytes
FROM {METADATA_CATALOG}.ducklake_table t WHERE t.end_snapshot IS NULL ORDER BY t.table_id ASC)"));
}

void ListFilesBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	auto table = input.GetConstantArgument(1);
	if (table.IsNull()) {
		throw BinderException("Table cannot be NULL");
	}
	auto schema = NamedArgument(input, "schema").value_or("main");
	std::string snapshot = "(SELECT max(snapshot_id) FROM {METADATA_CATALOG}.ducklake_snapshot)";
	auto snapshot_version = NamedArgument(input, "snapshot_version");
	auto snapshot_time = NamedArgument(input, "snapshot_time");
	if (snapshot_version && snapshot_time) {
		throw InvalidInputException("Either snapshot_version OR snapshot_time must be specified - not both");
	}
	if (auto version = snapshot_version) {
		snapshot = std::to_string(std::stoll(*version));
	} else if (auto time = snapshot_time) {
		snapshot = "(SELECT max(snapshot_id) FROM "
		           "{METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_time <= " +
		           SQLString(*time) + "::TIMESTAMPTZ)";
	}
	if (!snapshot_version && !snapshot_time) {
		auto &context = input.GetContext();
		auto &catalog = database.GetTransaction(context, true).Cast<DuckLakeTransaction>().GetCatalog(context);
		auto schema_state = catalog.FindSchema(schema);
		if (!schema_state) {
			throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG, "Schema with name " + schema + " does not exist!");
		}
		if (!catalog.FindTable(*schema_state, table.ToText())) {
			CheckNotView(catalog, schema_state.get(), table.ToText());
			throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG,
			                "Table with name " + table.ToText() + " does not exist!");
		}
	}
	auto visible = [&](const std::string &alias) {
		return " " + snapshot + " >= " + alias + ".begin_snapshot AND (" + snapshot + " < " + alias +
		       ".end_snapshot OR " + alias + ".end_snapshot IS NULL) ";
	};
	input.ReplaceWithQuery(
	    database.Format("SELECT " + FilePathSQL(database.data_path, "d") +
	                    " AS data_file, d.file_size_bytes::UBIGINT AS data_file_size_bytes, "
	                    "d.footer_size::UBIGINT AS "
	                    "data_file_footer_size, NULL::BLOB AS data_file_encryption_key, CASE "
	                    "WHEN del.path IS NULL THEN NULL ELSE " +
	                    FilePathSQL(database.data_path, "del") +
	                    " END AS delete_file, del.file_size_bytes::UBIGINT AS "
	                    "delete_file_size_bytes, del.footer_size::UBIGINT AS "
	                    "delete_file_footer_size, NULL::BLOB AS delete_file_encryption_key FROM "
	                    "{METADATA_CATALOG}.ducklake_schema "
	                    "s JOIN {METADATA_CATALOG}.ducklake_table t ON s.schema_id = t.schema_id "
	                    "JOIN "
	                    "{METADATA_CATALOG}.ducklake_data_file d ON d.table_id = t.table_id LEFT "
	                    "JOIN (SELECT * FROM "
	                    "{METADATA_CATALOG}.ducklake_delete_file del WHERE" +
	                    visible("del") + ") del ON del.data_file_id = d.data_file_id WHERE" + visible("s") + "AND" +
	                    visible("t") + "AND" + visible("d") + "AND s.schema_name = " + SQLString(schema) +
	                    " AND t.table_name = " + SQLString(table.ToText()) + " ORDER BY d.data_file_id ASC"));
}

//! The newest snapshot committed through this attachment
void LastCommittedSnapshotBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	auto last = database.GetLastCommit();
	input.ReplaceWithQuery("SELECT " + (last ? std::to_string(*last) : std::string("NULL")) + "::BIGINT AS id");
}

void SettingsBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery("SELECT 'duckdb' AS catalog_type, " + SQLString(DUCKLAKE_VERSION) +
	                       " AS extension_version, " + SQLString(database.data_path) + " AS data_path");
}

void OptionsBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery(database.Format(R"(
SELECT m.key AS option_name, NULL::VARCHAR AS description, m.value,
	CASE WHEN m.scope IS NULL THEN 'GLOBAL' ELSE upper(m.scope) END AS scope,
	CASE WHEN m.scope = 'schema' THEN s.schema_name WHEN m.scope = 'table' THEN ts.schema_name || '.' || t.table_name END
		AS scope_entry
FROM {METADATA_CATALOG}.ducklake_metadata m
LEFT JOIN {METADATA_CATALOG}.ducklake_schema s ON m.scope = 'schema' AND s.schema_id = m.scope_id AND s.end_snapshot IS NULL
LEFT JOIN {METADATA_CATALOG}.ducklake_table t ON m.scope = 'table' AND t.table_id = m.scope_id AND t.end_snapshot IS NULL
LEFT JOIN {METADATA_CATALOG}.ducklake_schema ts ON ts.schema_id = t.schema_id AND ts.end_snapshot IS NULL
ORDER BY m.key ASC)"));
}

//! A value cast through SQL, which reports a value that does not convert
std::string CastText(Connection &conn, const Value &value, const std::string &type) {
	auto rows = FetchAll(conn.Execute("SELECT CAST(" + value.ToSQLString() + " AS " + type + ")::VARCHAR"));
	return GetText(rows[0][0]);
}

std::string BoolText(Connection &conn, const Value &value) {
	return Lower(CastText(conn, value, "BOOLEAN"));
}

} // namespace

namespace {
const char *const OPTIONS[] = {"parquet_compression",
                               "parquet_version",
                               "parquet_compression_level",
                               "data_inlining_row_limit",
                               "parquet_row_group_size",
                               "parquet_row_group_size_bytes",
                               "target_file_size",
                               "require_commit_message",
                               "hive_file_pattern",
                               "rewrite_delete_threshold",
                               "delete_older_than",
                               "expire_older_than",
                               "auto_compact",
                               "per_thread_output",
                               "write_deletion_vectors",
                               "sort_on_insert",
                               "skip_stats_columns"};
} // namespace

bool IsDuckLakeOption(const std::string &option) {
	return std::find_if(std::begin(OPTIONS), std::end(OPTIONS), [&](const char *name) { return option == name; }) !=
	       std::end(OPTIONS);
}

std::string NormalizeOption(Connection &conn, const std::string &option, const Value &value) {
	if (!IsDuckLakeOption(option)) {
		throw NotImplementedException("Unsupported option " + option);
	}
	if (value.IsNull()) {
		if (option == "skip_stats_columns") {
			return std::string();
		}
		throw BinderException("The " + option + " option can't be null.");
	}
	if (option == "parquet_compression") {
		auto codec = Lower(value.ToText());
		static const char *const CODECS[] = {"uncompressed", "snappy", "gzip", "zstd", "brotli", "lz4", "lz4_raw"};
		if (std::find(std::begin(CODECS), std::end(CODECS), codec) == std::end(CODECS)) {
			throw NotImplementedException("Unsupported codec \"" + value.ToText() +
			                              "\" for parquet, supported options are "
			                              "uncompressed, snappy, gzip, zstd, "
			                              "brotli, lz4, lz4_raw");
		}
		return codec;
	}
	if (option == "parquet_version") {
		auto version = CastText(conn, value, "UBIGINT");
		if (version != "1" && version != "2") {
			throw NotImplementedException("Only Parquet version 1 and 2 are supported");
		}
		return "V" + version;
	}
	if (option == "parquet_compression_level") {
		auto level = CastText(conn, value, "BIGINT");
		// the parquet writer checks the level, which writes only pass to it for
		// zstd
		conn.Execute("EXPLAIN COPY (SELECT 1 AS i) TO "
		             "'ducklake-level-check.parquet' (FORMAT parquet, COMPRESSION "
		             "zstd, COMPRESSION_LEVEL " +
		             level + ")")
		    .Drain();
		return level;
	}
	if (option == "data_inlining_row_limit") {
		return CastText(conn, value, "UBIGINT");
	}
	if (option == "parquet_row_group_size") {
		auto size = CastText(conn, value, "UBIGINT");
		if (size == "0") {
			throw NotImplementedException("Row group size cannot be 0");
		}
		return size;
	}
	if (option == "parquet_row_group_size_bytes" || option == "target_file_size") {
		auto text = value.ToText();
		auto lower = Lower(text);
		if (lower == "-1" || lower == "none" || lower == "unlimited" || lower == "infinite") {
			if (option == "target_file_size") {
				return std::to_string(std::numeric_limits<int64_t>::max());
			}
			throw InvalidInputException("Row group size bytes must be a finite size, not \"" + text + "\"");
		}
		auto size = ParseSize(text);
		if (size == 0 && option == "parquet_row_group_size_bytes") {
			throw NotImplementedException("Row group size bytes cannot be 0");
		}
		return std::to_string(size);
	}
	if (option == "require_commit_message" || option == "hive_file_pattern" || option == "auto_compact" ||
	    option == "per_thread_output" || option == "write_deletion_vectors" || option == "sort_on_insert") {
		return BoolText(conn, value);
	}
	if (option == "rewrite_delete_threshold") {
		auto threshold = std::stod(CastText(conn, value, "DOUBLE"));
		if (threshold < 0 || threshold > 1) {
			throw BinderException("The rewrite_delete_threshold must be between 0 and 1");
		}
		return std::to_string(threshold);
	}
	if (option == "delete_older_than" || option == "expire_older_than") {
		auto text = value.ToText();
		if (!text.empty()) {
			try {
				CastText(conn, value, "INTERVAL");
			} catch (std::exception &) {
				throw BinderException(option + " is not a valid interval value.");
			}
		}
		return text;
	}
	return value.ToText();
}

namespace {

//! The first GEOMETRY or VARIANT field of a column, whose bounds cannot be skipped
const DLColumn *FindStatsUnsupportedField(const DLColumn &column) {
	auto type = Lower(column.type);
	if (type == "geometry" || type == "variant") {
		return &column;
	}
	for (auto &child : column.children) {
		if (auto result = FindStatsUnsupportedField(child)) {
			return result;
		}
	}
	return nullptr;
}

std::string Upper(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::toupper(c); });
	return text;
}

//! The field ids of the columns a skip_stats_columns value names, which survive renames
std::string ResolveSkippedStatsColumns(const DLTableState &table, const Value &value) {
	std::vector<std::string> names;
	if (value.IsNull()) {
		return std::string();
	}
	if (value.GetLogicalType().GetTypeId() == LogicalTypeId::LIST) {
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			auto child = value.GetChild(i);
			if (!child.IsNull()) {
				names.push_back(child.ToText());
			}
		}
	} else {
		auto name = value.ToText();
		if (!name.empty()) {
			names.push_back(std::move(name));
		}
	}
	std::string result;
	std::set<int64_t> seen;
	for (auto &name : names) {
		auto lower = Lower(name);
		auto column = std::find_if(table.columns.begin(), table.columns.end(),
		                           [&](const DLColumn &entry) { return Lower(entry.name) == lower; });
		if (column == table.columns.end()) {
			throw BinderException("Column \"" + name + "\" does not exist in table \"" + table.name + "\"");
		}
		if (auto unsupported = FindStatsUnsupportedField(*column)) {
			if (unsupported == &*column) {
				throw NotImplementedException("Statistics cannot be skipped for " + Upper(column->type) + " columns");
			}
			throw NotImplementedException("Statistics cannot be skipped for column \"" + column->name +
			                              "\" - it contains a " + Upper(unsupported->type) + " field (\"" +
			                              unsupported->name + "\")");
		}
		for (auto &field : table.partition) {
			if (field.column_id == column->id) {
				throw InvalidInputException("Statistics cannot be skipped for partition column \"" + column->name +
				                            "\"");
			}
		}
		if (seen.insert(column->id).second) {
			result += (result.empty() ? "" : ",") + std::to_string(column->id);
		}
	}
	return result;
}

//! Writes the option to the metadata right away, outside of the transaction
void SetOptionBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	if (database.read_only) {
		throw InvalidInputException("Cannot set an option of the read-only DuckLake \"" + database.name + "\"");
	}
	auto option_value = input.GetConstantArgument(1);
	if (option_value.IsNull()) {
		throw InvalidInputException("Option name cannot be NULL");
	}
	auto option = Lower(option_value.ToText());
	auto value = input.GetConstantArgument(2);
	// the set_option macro passes NULL for an omitted scope
	auto table = NamedArgument(input, "table_name", true);
	auto schema = NamedArgument(input, "schema", true);
	auto conn = context.Connect();
	auto stored = NormalizeOption(conn, option, value);
	if (option == "skip_stats_columns") {
		if (!table) {
			throw InvalidInputException("The 'skip_stats_columns' option can only be set for a specific table - pass "
			                            "table_name");
		}
		auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
		auto &catalog = transaction.GetCatalog(context);
		auto schema_state = catalog.FindSchema(schema.value_or("main"));
		auto table_state = schema_state ? catalog.FindTable(*schema_state, *table) : nullptr;
		if (table_state) {
			stored = ResolveSkippedStatsColumns(*table_state, value);
		}
	}
	if ((schema || table) && (option == "expire_older_than" || option == "delete_older_than")) {
		throw InvalidInputException("The '" + option +
		                            "' option can only be set globally, not for a "
		                            "specific schema or table");
	}
	std::string scope = "NULL";
	std::string scope_id = "NULL";
	auto current = "end_snapshot IS NULL";
	if (table) {
		auto rows = FetchAll(conn.Execute(
		    database.Format(std::string("SELECT t.table_id FROM {METADATA_CATALOG}.ducklake_table t JOIN "
		                                "{METADATA_CATALOG}.ducklake_schema s USING (schema_id) WHERE t.") +
		                    current + " AND s." + current + " AND t.table_name = " + SQLString(*table) +
		                    " AND s.schema_name = " + SQLString(schema.value_or("main")))));
		if (rows.empty()) {
			auto &transaction = database.GetTransaction(context, true).Cast<DuckLakeTransaction>();
			auto &catalog = transaction.GetCatalog(context);
			auto schema_state = catalog.FindSchema(schema.value_or("main"));
			CheckNotView(catalog, schema_state.get(), *table);
			throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG, "Table with name " + *table + " does not exist!");
		}
		scope = "'table'";
		scope_id = std::to_string(GetInt(rows[0][0]));
	} else if (schema) {
		auto rows = FetchAll(conn.Execute(
		    database.Format(std::string("SELECT schema_id FROM {METADATA_CATALOG}.ducklake_schema WHERE ") + current +
		                    " AND schema_name = " + SQLString(*schema))));
		if (rows.empty()) {
			throw InvalidInputException("Schema \"" + *schema + "\" not found in DuckLake \"" + database.name + "\"");
		}
		scope = "'schema'";
		scope_id = std::to_string(GetInt(rows[0][0]));
	}
	auto match = "key = " + SQLString(option) + " AND scope IS NOT DISTINCT FROM " + scope +
	             " AND scope_id IS NOT DISTINCT FROM " + scope_id;
	conn.Execute("BEGIN TRANSACTION").Drain();
	try {
		conn.Execute(database.Format("DELETE FROM {METADATA_CATALOG}.ducklake_metadata WHERE " + match)).Drain();
		// a NULL list of columns clears skip_stats_columns
		if (!value.IsNull() || option == "skip_stats_columns") {
			conn.Execute(database.Format("INSERT INTO {METADATA_CATALOG}.ducklake_metadata VALUES (" +
			                             SQLString(option) + ", " + SQLString(stored) + ", " + scope + ", " + scope_id +
			                             ")"))
			    .Drain();
		}
		conn.Execute("COMMIT").Drain();
	} catch (...) {
		conn.Execute("ROLLBACK").Drain();
		throw;
	}
	input.ReplaceWithQuery("SELECT true AS Success WHERE false");
}

void UnreachableBind(TableFunction::BindInput &) {
	throw InvalidInputException("DuckLake functions are replaced by queries before they are bound");
}

void UnreachableExec(TableFunction::ExecInput &) {
}

} // namespace

void RegisterBindReplace(Extension &extension, Factory &factory, const std::string &name,
                         TableFunction::BindReplaceCallback callback, idx_t positional,
                         const std::vector<std::string> &named, const std::vector<std::string> &types) {
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.WithSignature([&](FunctionSignature &signature) {
		for (idx_t i = 0; i < positional; i++) {
			auto type = i < types.size() ? types[i] : "VARCHAR";
			signature.AddParameter(type == "ANY" ? factory.CreateType(LogicalTypeId::ANY) : factory.ParseType(type));
		}
		for (auto &parameter : named) {
			// "name", "name TYPE" or "name TYPE=default"
			auto space = parameter.find(' ');
			auto parameter_name = parameter.substr(0, space);
			auto type_name = space == std::string::npos ? std::string("VARCHAR") : parameter.substr(space + 1);
			auto equals = type_name.find('=');
			auto type = factory.ParseType(type_name.substr(0, equals));
			auto default_value = Value::CreateNull(factory, type);
			auto unset = UnsetDefault(type_name.substr(0, equals));
			if (equals != std::string::npos) {
				auto text = type_name.substr(equals + 1);
				default_value = Value::Create(factory, varchar_t(text)).Cast(factory, type);
			} else if (unset) {
				default_value = Value::Create(factory, varchar_t(*unset)).Cast(factory, type);
			}
			signature.AddParameter(parameter_name, type, default_value);
		}
	});
	function.SetBindReplaceCallback(callback);
	function.SetBindCallback(UnreachableBind);
	function.SetExecCallback(UnreachableExec);
	extension.Register(function);
}

void RegisterFunctions(Extension &extension, Factory &factory) {
	RegisterBindReplace(extension, factory, "ducklake_snapshots", SnapshotsBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_current_snapshot", CurrentSnapshotBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_table_info", TableInfoBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_list_files", ListFilesBindReplace, 2,
	                    {"schema", "snapshot_version BIGINT", "snapshot_time TIMESTAMPTZ"});
	RegisterBindReplace(extension, factory, "ducklake_last_committed_snapshot", LastCommittedSnapshotBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_settings", SettingsBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_options", OptionsBindReplace, 1);
	RegisterMaintenanceFunctions(extension, factory);
	RegisterMurmur3(extension, factory);
	RegisterBindReplace(extension, factory, "ducklake_set_option", SetOptionBindReplace, 3, {"table_name", "schema"},
	                    {"VARCHAR", "VARCHAR", "ANY"});
}

} // namespace ducklake_v2

using namespace duckdb::cxx;

namespace {

void RegisterSetting(Extension &extension, Factory &factory, const char *name, const char *description,
                     const Value &default_value) {
	auto option = CustomOption::Create(factory);
	option.SetName(name)
	    .SetDescription(description)
	    .SetDefaultValue(default_value)
	    .SetDefaultScope(SettingScope::GLOBAL);
	extension.Register(option);
}

} // namespace

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();
	RegisterSetting(extension, factory, "ducklake_max_retry_count",
	                "The maximum amount of retry attempts for a ducklake transaction",
	                Value::Create(factory, static_cast<uint64_t>(10)));
	RegisterSetting(extension, factory, "ducklake_retry_wait_ms", "Time between retries",
	                Value::Create(factory, static_cast<uint64_t>(100)));
	RegisterSetting(extension, factory, "ducklake_retry_backoff",
	                "Backoff factor for exponentially increasing retry wait time", Value::Create(factory, 1.5));
	RegisterSetting(extension, factory, "ducklake_default_data_inlining_row_limit",
	                "Default row limit for data inlining (0 disables inlining)",
	                Value::Create(factory, static_cast<uint64_t>(10)));
	RegisterSetting(extension, factory, "ducklake_default_version", "Default DuckLake version for new catalogs",
	                Value::CreateNull(factory, factory.ParseType("VARCHAR")));
	RegisterSetting(extension, factory, "ducklake_target_file_size", "Target file size for insertion and compaction",
	                Value::CreateNull(factory, factory.ParseType("VARCHAR")));
	RegisterSetting(extension, factory, "ducklake_write_deletion_vectors",
	                "[EXPERIMENTAL] Write Iceberg V3 deletion vectors (puffin) "
	                "instead of positional delete files "
	                "(parquet)",
	                Value::Create(factory, false));
	auto catalog = VirtualCatalog::Create<ducklake_v2::DuckLakeDatabase>(factory, ducklake_v2::DUCKLAKE_TYPE);
	catalog.SetTimeTravel(true);
	catalog.SetTableClauseSupported(TableClause::PARTITIONED_BY)
	    .SetTableClauseSupported(TableClause::SORTED_BY)
	    .SetTableClauseSupported(TableClause::WITH_OPTIONS);
	extension.Register(catalog);
	auto log_type = LogType::Create(factory);
	log_type.SetName(ducklake_v2::METADATA_LOG_TYPE)
	    .SetLevel(LogLevel::LOG_DEBUG)
	    .SetStructuredType(factory.ParseType("STRUCT(catalog VARCHAR, query VARCHAR, elapsed_ms BIGINT)"));
	extension.Register(log_type);
	ducklake_v2::RegisterInlinedFileSystem(extension);
	ducklake_v2::RegisterFunctions(extension, factory);
}
