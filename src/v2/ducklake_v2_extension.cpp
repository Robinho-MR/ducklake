#include "ducklake_v2.hpp"

namespace ducklake_v2 {

namespace {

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
		throw InvalidInputException("The DuckLake catalog name cannot be NULL");
	}
	return value.ToText();
}

std::optional<std::string> NamedArgument(TableFunction::BindReplaceInput &input, const std::string &name) {
	auto index = input.FindArg(name);
	if (!index) {
		return std::nullopt;
	}
	auto value = input.TryGetConstantArgument(*index);
	if (!value || value->IsNull()) {
		return std::nullopt;
	}
	return value->ToText();
}

void SnapshotsBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	// changes_made lists kind:value entries, which the result groups by kind
	input.ReplaceWithQuery(database.Format(R"(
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
FROM {METADATA_CATALOG}.ducklake_snapshot LEFT JOIN {METADATA_CATALOG}.ducklake_snapshot_changes USING (snapshot_id)
ORDER BY snapshot_id ASC)"));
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
		throw InvalidInputException("The table name cannot be NULL");
	}
	auto schema = NamedArgument(input, "schema").value_or("main");
	std::string snapshot = "(SELECT max(snapshot_id) FROM {METADATA_CATALOG}.ducklake_snapshot)";
	if (auto version = NamedArgument(input, "snapshot_version")) {
		snapshot = std::to_string(std::stoll(*version));
	} else if (auto time = NamedArgument(input, "snapshot_time")) {
		snapshot = "(SELECT max(snapshot_id) FROM "
		           "{METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_time <= " +
		           SQLString(*time) + "::TIMESTAMPTZ)";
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

//! Nothing is inlined: every row is written to a data file, so there is nothing
//! to flush
void FlushInlinedDataBindReplace(TableFunction::BindReplaceInput &input) {
	DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery("SELECT NULL::VARCHAR AS schema_name, NULL::VARCHAR "
	                       "AS table_name, NULL::BIGINT AS "
	                       "rows_flushed WHERE false");
}

//! The snapshot this connection committed last: the newest one, as DuckLake
//! keeps no per-connection record
void LastCommittedSnapshotBindReplace(TableFunction::BindReplaceInput &input) {
	auto &database = DuckLakeDatabase::Find(input.GetContext(), CatalogArgument(input));
	input.ReplaceWithQuery(database.Format("SELECT max(snapshot_id) AS id FROM "
	                                       "{METADATA_CATALOG}.ducklake_snapshot"));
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
	auto table = NamedArgument(input, "table_name");
	auto schema = NamedArgument(input, "schema");
	if (value.IsNull() && option != "skip_stats_columns") {
		throw InvalidInputException("The " + option + " option can't be null.");
	}
	auto conn = context.Connect();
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
			throw InvalidInputException("Table \"" + *table + "\" not found in DuckLake \"" + database.name + "\"");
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
		if (!value.IsNull()) {
			conn.Execute(database.Format("INSERT INTO {METADATA_CATALOG}.ducklake_metadata VALUES (" +
			                             SQLString(option) + ", " + SQLString(value.ToText()) + ", " + scope + ", " +
			                             scope_id + ")"))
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

void RegisterBindReplace(Extension &extension, Factory &factory, const std::string &name,
                         TableFunction::BindReplaceCallback callback, idx_t positional,
                         const std::vector<std::string> &named = {}, const std::vector<std::string> &types = {}) {
	auto function = TableFunction::Create(factory);
	function.SetName(name);
	function.WithSignature([&](FunctionSignature &signature) {
		for (idx_t i = 0; i < positional; i++) {
			auto type = i < types.size() ? types[i] : "VARCHAR";
			signature.AddParameter(type == "ANY" ? factory.CreateType(LogicalTypeId::ANY) : factory.ParseType(type));
		}
		for (auto &parameter : named) {
			signature.AddParameter(parameter, factory.ParseType("VARCHAR"),
			                       Value::CreateNull(factory, factory.ParseType("VARCHAR")));
		}
	});
	function.SetBindReplaceCallback(callback);
	function.SetBindCallback(UnreachableBind);
	function.SetExecCallback(UnreachableExec);
	extension.Register(function);
}

} // namespace

void RegisterFunctions(Extension &extension, Factory &factory) {
	RegisterBindReplace(extension, factory, "ducklake_snapshots", SnapshotsBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_current_snapshot", CurrentSnapshotBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_table_info", TableInfoBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_flush_inlined_data", FlushInlinedDataBindReplace, 1,
	                    {"schema_name", "table_name"});
	RegisterBindReplace(extension, factory, "ducklake_list_files", ListFilesBindReplace, 2,
	                    {"schema", "snapshot_version", "snapshot_time"});
	RegisterBindReplace(extension, factory, "ducklake_last_committed_snapshot", LastCommittedSnapshotBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_settings", SettingsBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_options", OptionsBindReplace, 1);
	RegisterBindReplace(extension, factory, "ducklake_set_option", SetOptionBindReplace, 3, {"table_name", "schema"},
	                    {"VARCHAR", "VARCHAR", "ANY"});
}

} // namespace ducklake_v2

using namespace duckdb::cxx;

DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();
	auto catalog = VirtualCatalog::Create<ducklake_v2::DuckLakeDatabase>(factory, ducklake_v2::DUCKLAKE_TYPE);
	catalog.SetTimeTravel(true);
	extension.Register(catalog);
	ducklake_v2::RegisterFunctions(extension, factory);
}
