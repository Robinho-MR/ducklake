#include "ducklake_v2.hpp"

#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace ducklake_v2 {

//===--------------------------------------------------------------------===//
// Maintenance functions: compaction, snapshot expiry, file cleanup and the
// change feed. Each one commits its metadata changes on a connection of its
// own, in a transaction of its own.
//===--------------------------------------------------------------------===//
namespace {

using Rows = std::vector<std::vector<Value>>;

//! A transaction on the metadata, on a connection of its own
class MetadataWriter {
public:
	MetadataWriter(Context &context, DuckLakeDatabase &database) : database(database), conn(context.Connect()) {
		conn.Execute("BEGIN TRANSACTION").Drain();
	}
	~MetadataWriter() {
		if (!finished) {
			try {
				conn.Execute("ROLLBACK").Drain();
			} catch (...) {
			}
		}
	}

	Rows Query(const std::string &sql) {
		return FetchAll(conn.Execute(database.Format(sql)));
	}
	void Execute(const std::string &sql) {
		ExecuteAll(conn, database.Format(sql));
	}
	void Commit() {
		conn.Execute("COMMIT").Drain();
		finished = true;
	}

	DuckLakeDatabase &database;
	Connection conn;

private:
	bool finished = false;
};


std::optional<Value> NamedValue(TableFunction::BindReplaceInput &input, const std::string &name) {
	auto index = input.FindArg(name);
	if (!index) {
		return std::nullopt;
	}
	auto value = input.TryGetConstantArgument(*index);
	if (!value) {
		return std::nullopt;
	}
	CheckNamedNotNull(name, *value);
	if (value->IsNull() || IsUnsetArgument(*value)) {
		return std::nullopt;
	}
	return value;
}

//! Fails when a named argument is given as NULL
void CheckNotNull(TableFunction::BindReplaceInput &input, const std::string &name, const std::string &type) {
	auto index = input.FindArg(name);
	if (!index) {
		return;
	}
	auto value = input.TryGetConstantArgument(*index);
	if (value && value->IsNull()) {
		throw InvalidInputException(name + " option must be a non-null " + type);
	}
}

bool NamedBool(TableFunction::BindReplaceInput &input, const std::string &name) {
	auto value = NamedValue(input, name);
	return value && Lower(value->ToText()) == "true";
}

std::string IdList(const std::vector<int64_t> &ids) {
	std::string result;
	for (idx_t i = 0; i < ids.size(); i++) {
		result += (i == 0 ? "" : ", ") + std::to_string(ids[i]);
	}
	return result;
}

//! The value of an option for a table: set for the table, its schema or
//! globally, in that order
std::optional<std::string> GetOption(MetadataWriter &writer, const std::string &key, int64_t schema_id = -1,
                                     int64_t table_id = -1) {
	auto rows = writer.Query("SELECT value FROM {METADATA_CATALOG}.ducklake_metadata WHERE key = " + SQLString(key) +
	                         " AND (scope IS NULL OR (scope = 'schema' AND scope_id = " + std::to_string(schema_id) +
	                         ") OR (scope = 'table' AND scope_id = " + std::to_string(table_id) +
	                         ")) ORDER BY CASE WHEN scope = 'table' THEN 0 WHEN scope = 'schema' THEN "
	                         "1 ELSE 2 END "
	                         "LIMIT 1");
	if (rows.empty() || rows[0][0].IsNull()) {
		return std::nullopt;
	}
	return GetText(rows[0][0]);
}

//! Each table's newest version, and each schema's, to resolve the paths of
//! files of tables that may have been dropped
const char *LATEST_TABLES = "(SELECT * FROM {METADATA_CATALOG}.ducklake_table QUALIFY row_number() "
                            "OVER "
                            "(PARTITION BY table_id ORDER BY begin_snapshot DESC) = 1)";
const char *LATEST_SCHEMAS = "(SELECT * FROM {METADATA_CATALOG}.ducklake_schema QUALIFY row_number() "
                             "OVER "
                             "(PARTITION BY schema_id ORDER BY begin_snapshot DESC) = 1)";

//! The id and absolute path of the files a query selects, given as `u` with
//! table_id, path and path_is_relative
Rows ResolveFiles(MetadataWriter &writer, const std::string &id_column, const std::string &files) {
	return writer.Query("SELECT u." + id_column + ", " + FilePathSQL(writer.database.data_path, "u") + " FROM (" +
	                    files + ") u JOIN " + LATEST_TABLES + " t ON t.table_id = u.table_id JOIN " + LATEST_SCHEMAS +
	                    " s ON s.schema_id = t.schema_id");
}

void ScheduleForDeletion(MetadataWriter &writer, const Rows &files) {
	if (files.empty()) {
		return;
	}
	std::string values;
	for (idx_t i = 0; i < files.size(); i++) {
		values += (i == 0 ? "(" : ", (") + std::to_string(GetInt(files[i][0])) + ", " +
		          SQLString(GetText(files[i][1])) + ", false, NOW())";
	}
	writer.Execute("INSERT INTO {METADATA_CATALOG}.ducklake_files_scheduled_for_deletion "
	               "VALUES " +
	               values);
}

//! The files of a file table no remaining snapshot sees
std::string UnusedFilesQuery(const std::string &file_table, const std::string &id_column, const std::string &filter) {
	return "SELECT f." + id_column + ", f.table_id, f.path, f.path_is_relative FROM {METADATA_CATALOG}." + file_table +
	       " f ASOF LEFT JOIN {METADATA_CATALOG}.ducklake_snapshot s ON "
	       "f.begin_snapshot <= s.snapshot_id "
	       "WHERE " +
	       filter +
	       "(f.end_snapshot IS NOT NULL AND (s.snapshot_id IS NULL OR "
	       "s.snapshot_id >= f.end_snapshot))";
}

//! Deletes snapshots, and whatever only they saw
void DeleteSnapshots(MetadataWriter &writer, const std::vector<int64_t> &snapshot_ids) {
	writer.Execute("DELETE FROM {METADATA_CATALOG}.ducklake_snapshot WHERE "
	               "snapshot_id IN (" +
	               IdList(snapshot_ids) + ")");
	auto table_rows = writer.Query(R"(
SELECT DISTINCT table_id FROM {METADATA_CATALOG}.ducklake_table t
WHERE end_snapshot IS NOT NULL AND NOT EXISTS (
	SELECT snapshot_id FROM {METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id >= begin_snapshot AND snapshot_id < end_snapshot)
AND NOT EXISTS (
	SELECT 1 FROM {METADATA_CATALOG}.ducklake_table t2 WHERE t2.table_id = t.table_id AND (t2.end_snapshot IS NULL OR EXISTS (
		SELECT snapshot_id FROM {METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id >= t2.begin_snapshot AND snapshot_id < t2.end_snapshot)))
)");
	std::vector<int64_t> tables;
	for (auto &row : table_rows) {
		tables.push_back(GetInt(row[0]));
	}
	std::string table_filter = tables.empty() ? "" : "f.table_id IN (" + IdList(tables) + ") OR ";
	// inlined rows no snapshot sees any more are deleted, and the inlined data tables of tables that are gone dropped
	for (auto &inlined : writer.Query("SELECT table_id, table_name FROM "
	                                  "{METADATA_CATALOG}.ducklake_inlined_data_tables")) {
		auto name = SQLIdentifier(GetText(inlined[1]));
		if (std::find(tables.begin(), tables.end(), GetInt(inlined[0])) != tables.end()) {
			writer.Execute("DROP TABLE IF EXISTS {METADATA_CATALOG}." + name);
			continue;
		}
		writer.Execute("DELETE FROM {METADATA_CATALOG}." + name +
		               " WHERE {INLINED_END} IS NOT NULL AND NOT EXISTS (SELECT snapshot_id FROM "
		               "{METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id >= {INLINED_BEGIN} AND snapshot_id < "
		               "{INLINED_END})");
	}

	auto data_files =
	    ResolveFiles(writer, "data_file_id", UnusedFilesQuery("ducklake_data_file", "data_file_id", table_filter));
	std::vector<int64_t> data_file_ids;
	for (auto &row : data_files) {
		data_file_ids.push_back(GetInt(row[0]));
	}
	if (!data_file_ids.empty()) {
		for (auto name : {"ducklake_data_file", "ducklake_file_column_stats", "ducklake_file_variant_stats",
		                  "ducklake_file_partition_value"}) {
			writer.Execute(std::string("DELETE FROM {METADATA_CATALOG}.") + name + " WHERE data_file_id IN (" +
			               IdList(data_file_ids) + ")");
		}
		ScheduleForDeletion(writer, data_files);
	}
	std::string file_filter = data_file_ids.empty() ? "" : "f.data_file_id IN (" + IdList(data_file_ids) + ") OR ";
	auto delete_files =
	    ResolveFiles(writer, "delete_file_id",
	                 UnusedFilesQuery("ducklake_delete_file", "delete_file_id", table_filter + file_filter));
	if (!delete_files.empty()) {
		std::vector<int64_t> ids;
		for (auto &row : delete_files) {
			ids.push_back(GetInt(row[0]));
		}
		writer.Execute("DELETE FROM {METADATA_CATALOG}.ducklake_delete_file WHERE "
		               "delete_file_id IN (" +
		               IdList(ids) + ")");
		ScheduleForDeletion(writer, delete_files);
	}
	if (!tables.empty()) {
		for (auto name : {"ducklake_table", "ducklake_table_stats", "ducklake_table_column_stats",
		                  "ducklake_partition_info", "ducklake_partition_column", "ducklake_column",
		                  "ducklake_column_tag", "ducklake_sort_info", "ducklake_sort_expression",
		                  "ducklake_schema_versions", "ducklake_inlined_data_tables", "ducklake_column_mapping"}) {
			writer.Execute(std::string("DELETE FROM {METADATA_CATALOG}.") + name + " WHERE table_id IN (" +
			               IdList(tables) + ")");
		}
		writer.Execute("DELETE FROM {METADATA_CATALOG}.ducklake_metadata WHERE "
		               "scope = 'table' AND scope_id IN (" +
		               IdList(tables) + ")");
	}
	for (auto name : {"ducklake_schema", "ducklake_view", "ducklake_tag", "ducklake_macro"}) {
		writer.Execute(std::string("DELETE FROM {METADATA_CATALOG}.") + name +
		               " WHERE end_snapshot IS NOT NULL AND NOT EXISTS (SELECT "
		               "snapshot_id FROM "
		               "{METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id >= "
		               "begin_snapshot AND snapshot_id < "
		               "end_snapshot)");
	}
	writer.Execute("DELETE FROM {METADATA_CATALOG}.ducklake_metadata WHERE scope "
	               "= 'schema' AND NOT EXISTS (SELECT "
	               "schema_id FROM {METADATA_CATALOG}.ducklake_schema WHERE "
	               "schema_id = scope_id)");
	for (auto name : {"ducklake_macro_impl", "ducklake_macro_parameters"}) {
		writer.Execute(std::string("DELETE FROM {METADATA_CATALOG}.") + name +
		               " tbl WHERE NOT EXISTS (SELECT 1 FROM "
		               "{METADATA_CATALOG}.ducklake_macro m WHERE m.macro_id = "
		               "tbl.macro_id)");
	}
}

//! The cut-off of an option such as expire_older_than, as SQL
std::string OlderThanSQL(const std::string &interval) {
	// through TIMESTAMP, whose arithmetic does not need ICU
	return "CAST(CAST(NOW() AS TIMESTAMP) - CAST(" + SQLString(interval) + " AS INTERVAL) AS TIMESTAMPTZ)";
}

void ExpireSnapshotsBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	CheckNotNull(input, "dry_run", "boolean");
	CheckNotNull(input, "older_than", "timestamp");
	auto dry_run = NamedBool(input, "dry_run");
	auto versions = NamedValue(input, "versions");
	auto older_than = NamedValue(input, "older_than");
	if (versions && older_than) {
		throw InvalidInputException("ducklake_expire_snapshots: cannot specify both 'versions' and "
		                            "'older_than' "
		                            "parameters at the same time. Please use only one criterion.");
	}
	MetadataWriter writer(context, database);
	std::string filter;
	if (versions) {
		std::vector<int64_t> ids;
		for (idx_t i = 0; i < versions->GetChildCount(); i++) {
			auto child = versions->GetChild(i);
			if (child.IsNull()) {
				continue;
			}
			auto id = GetInt(child);
			if (id < 0) {
				throw BinderException("The versions option must only contain non-negative snapshot ids.");
			}
			ids.push_back(id);
		}
		if (!ids.empty()) {
			filter = "snapshot_id IN (" + IdList(ids) + ")";
		}
	} else if (older_than) {
		filter = "snapshot_time < " + older_than->ToSQLString();
	} else if (auto option = GetOption(writer, "expire_older_than")) {
		if (!option->empty()) {
			filter = "snapshot_time < " + OlderThanSQL(*option);
		}
	}
	std::string snapshots = "(SELECT NULL::BIGINT AS snapshot_id, "
	                        "NULL::TIMESTAMPTZ AS snapshot_time, NULL::BIGINT AS "
	                        "schema_version WHERE false)";
	if (!filter.empty()) {
		// the newest snapshot is never expired
		auto rows = writer.Query("SELECT snapshot_id, epoch_us(snapshot_time), schema_version FROM "
		                         "{METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id <> (SELECT "
		                         "max(snapshot_id) "
		                         "FROM {METADATA_CATALOG}.ducklake_snapshot) AND (" +
		                         filter + ") ORDER BY snapshot_id");
		std::vector<int64_t> ids;
		std::string values;
		for (auto &row : rows) {
			ids.push_back(GetInt(row[0]));
			values += std::string(values.empty() ? "" : ", ") + "(" + std::to_string(GetInt(row[0])) +
			          ", make_timestamp(" + std::to_string(GetInt(row[1])) + ")::TIMESTAMPTZ, " +
			          std::to_string(GetInt(row[2])) + ")";
		}
		if (!ids.empty()) {
			snapshots = "(SELECT * FROM (VALUES " + values + ") v(snapshot_id, snapshot_time, schema_version))";
			if (!dry_run) {
				DeleteSnapshots(writer, ids);
				writer.Commit();
			}
		}
	}
	input.ReplaceWithQuery(database.Format(SnapshotsSQL(snapshots)));
}

//! The cut-off of a cleanup function as SQL, empty for every file: older_than, else delete_older_than unless
//! cleanup_all
std::string CleanupCutoff(TableFunction::BindReplaceInput &input, MetadataWriter &writer, const std::string &name) {
	CheckNotNull(input, "dry_run", "boolean");
	CheckNotNull(input, "cleanup_all", "boolean");
	CheckNotNull(input, "older_than", "timestamp");
	auto cleanup_all = NamedBool(input, "cleanup_all");
	auto older_than = NamedValue(input, "older_than");
	auto default_older_than = GetOption(writer, "delete_older_than").value_or("2 days");
	if ((cleanup_all && older_than) || (!cleanup_all && !older_than && default_older_than.empty())) {
		throw InvalidInputException(name + ": either cleanup_all OR older_than must be "
		                                   "specified.\n"
		                                   "You can also set a default value for file deletion via e.g., CALL "
		                                   "ducklake.set_option('delete_older_than', '1 week');");
	}
	if (older_than) {
		return older_than->ToSQLString();
	}
	if (!cleanup_all) {
		return OlderThanSQL(default_older_than);
	}
	return std::string();
}

void ReplaceWithPaths(TableFunction::BindReplaceInput &input, const std::vector<std::string> &paths) {
	if (paths.empty()) {
		input.ReplaceWithQuery("SELECT NULL::VARCHAR AS path WHERE false");
		return;
	}
	std::string list;
	for (auto &path : paths) {
		list += (list.empty() ? "" : ", ") + SQLString(path);
	}
	input.ReplaceWithQuery("SELECT unnest([" + list + "]::VARCHAR[]) AS path");
}

//! A path as the orphan cleanup compares them: local paths lexically normalized, remote ones by authority and
//! path, so that differently spelled paths to a file match
std::string ComparablePath(std::string path) {
	std::replace(path.begin(), path.end(), '\\', '/');
	auto scheme = path.find("://");
	if (scheme != std::string::npos && path.rfind("file://", 0) != 0) {
		auto start = scheme + 3;
		auto query = path.find('?', start);
		return path.substr(start, query == std::string::npos ? std::string::npos : query - start);
	}
	if (path.rfind("file://", 0) == 0) {
		path = path.substr(7);
	}
	bool absolute = !path.empty() && path[0] == '/';
	std::vector<std::string> parts;
	idx_t start = 0;
	while (start <= path.size()) {
		auto end = path.find('/', start);
		if (end == std::string::npos) {
			end = path.size();
		}
		auto part = path.substr(start, end - start);
		start = end + 1;
		if (part.empty() || part == ".") {
			continue;
		}
		if (part == ".." && !parts.empty() && parts.back() != "..") {
			parts.pop_back();
			continue;
		}
		parts.push_back(part);
	}
	std::string result = absolute ? "/" : "";
	for (idx_t i = 0; i < parts.size(); i++) {
		result += (i == 0 ? "" : "/") + parts[i];
	}
	return result;
}

void DeleteOrphanedFilesBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto dry_run = NamedBool(input, "dry_run");
	MetadataWriter writer(context, database);
	auto cutoff = CleanupCutoff(input, writer, "ducklake_delete_orphaned_files");
	// orphans belong to no table, so only the global auto_compact option turns their cleanup off
	auto auto_compact = GetOption(writer, "auto_compact");
	if (auto_compact && Lower(*auto_compact) == "false") {
		ReplaceWithPaths(input, {});
		return;
	}
	// the files of open transactions, collected before the metadata read and again after the listing
	std::set<std::string> known;
	for (auto &path : database.GetWrittenFiles()) {
		known.insert(ComparablePath(path));
	}
	auto file_paths = [&](const std::string &file_table) {
		return "SELECT " + FilePathSQL(database.data_path, "f") + " FROM {METADATA_CATALOG}." + file_table +
		       " f JOIN " + LATEST_TABLES + " t ON t.table_id = f.table_id JOIN " + LATEST_SCHEMAS +
		       " s ON s.schema_id = t.schema_id";
	};
	auto known_rows = writer.Query(file_paths("ducklake_data_file") + " UNION ALL " + file_paths("ducklake_delete_file") +
	                               " UNION ALL SELECT CASE WHEN path_is_relative IS DISTINCT FROM false THEN " +
	                               SQLString(database.data_path) +
	                               " || path ELSE path END FROM {METADATA_CATALOG}.ducklake_files_scheduled_for_deletion");
	for (auto &row : known_rows) {
		known.insert(ComparablePath(GetText(row[0])));
	}
	auto listed = writer.Query("SELECT filename FROM read_blob(" + SQLString(database.data_path + "**") +
	                           ") WHERE (suffix(filename, '.parquet') OR suffix(filename, '.puffin'))" +
	                           (cutoff.empty() ? std::string() : " AND last_modified < " + cutoff) +
	                           " ORDER BY filename");
	for (auto &path : database.GetWrittenFiles()) {
		known.insert(ComparablePath(path));
	}
	std::vector<std::string> orphans;
	// only files under the data path are the lake's to delete
	auto data_path = ComparablePath(database.data_path);
	if (!data_path.empty() && data_path.back() != '/') {
		data_path += '/';
	}
	for (auto &row : listed) {
		auto path = GetText(row[0]);
		auto comparable = ComparablePath(path);
		if (data_path.size() <= 1 || comparable.rfind(data_path, 0) != 0) {
			continue;
		}
		if (!known.count(comparable)) {
			orphans.push_back(std::move(path));
		}
	}
	if (!dry_run) {
		auto fs = context.GetFileSystem();
		for (auto &path : orphans) {
			fs.Remove(path);
		}
	}
	ReplaceWithPaths(input, orphans);
}

//! Sets the author, message and extra info of the snapshot the transaction commits
void SetCommitMessageBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	auto text = [&](idx_t index) -> std::optional<std::string> {
		auto value = input.GetConstantArgument(index);
		if (value.IsNull()) {
			return std::nullopt;
		}
		return value.ToText();
	};
	auto extra_info = NamedArgument(input, "extra_info", true);
	{
		std::lock_guard<std::mutex> guard(transaction.lock);
		transaction.commit_info_set = true;
		transaction.commit_author = text(1);
		transaction.commit_message = text(2);
		transaction.commit_extra_info = extra_info;
	}
	input.ReplaceWithQuery("SELECT true AS Success WHERE false");
}

void CleanupOldFilesBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto dry_run = NamedBool(input, "dry_run");
	MetadataWriter writer(context, database);
	auto cutoff = CleanupCutoff(input, writer, "ducklake_cleanup_old_files");
	std::string filter;
	if (!cutoff.empty()) {
		filter = " WHERE schedule_start < " + cutoff;
	}
	auto rows = writer.Query("SELECT data_file_id, CASE WHEN path_is_relative THEN " + SQLString(database.data_path) +
	                         " || path ELSE path END AS path FROM "
	                         "{METADATA_CATALOG}.ducklake_files_scheduled_for_deletion" +
	                         filter + " ORDER BY path");
	std::string paths;
	std::vector<int64_t> ids;
	for (auto &row : rows) {
		ids.push_back(GetInt(row[0]));
		paths += (paths.empty() ? "" : ", ") + SQLString(GetText(row[1]));
	}
	if (!dry_run && !ids.empty()) {
		auto fs = context.GetFileSystem();
		for (auto &row : rows) {
			fs.Remove(GetText(row[1]));
		}
		writer.Execute("DELETE FROM {METADATA_CATALOG}.ducklake_files_scheduled_for_deletion "
		               "WHERE data_file_id IN (" +
		               IdList(ids) + ")");
		writer.Commit();
	}
	if (paths.empty()) {
		input.ReplaceWithQuery("SELECT NULL::VARCHAR AS path WHERE false");
	} else {
		input.ReplaceWithQuery("SELECT unnest([" + paths + "]::VARCHAR[]) AS path");
	}
}

//===--------------------------------------------------------------------===//
// Compaction
//===--------------------------------------------------------------------===//

//! The columns of a table, plus the per-row snapshot and row ids a compacted
//! file may hold
std::vector<DLColumn> ColumnsWithInternal(const std::vector<DLColumn> &columns) {
	auto result = columns;
	for (auto internal :
	     {std::make_pair(SNAPSHOT_ID_FIELD_ID, SNAPSHOT_ID_COLUMN), std::make_pair(ROW_ID_FIELD_ID, ROW_ID_COLUMN)}) {
		DLColumn column;
		column.id = internal.first;
		column.name = internal.second;
		column.type = "int64";
		result.push_back(std::move(column));
	}
	return result;
}

//! The FIELD_IDS option of a compacted file
std::string CompactedFieldIds(Factory &factory, const std::vector<DLColumn> &columns, bool row_ids) {
	std::vector<std::pair<std::string, Value>> field_ids;
	for (auto &column : columns) {
		field_ids.emplace_back(column.name, MakeFieldId(factory, column));
	}
	field_ids.emplace_back(SNAPSHOT_ID_COLUMN, Value::Create(factory, static_cast<int32_t>(SNAPSHOT_ID_FIELD_ID)));
	if (row_ids) {
		field_ids.emplace_back(ROW_ID_COLUMN, Value::Create(factory, static_cast<int32_t>(ROW_ID_FIELD_ID)));
	}
	return Value::CreateStruct(factory, field_ids).ToSQLString();
}

std::string ColumnList(const std::vector<DLColumn> &columns, const std::string &alias) {
	std::string result;
	for (auto &column : columns) {
		result += (result.empty() ? "" : ", ") + alias + "." + SQLIdentifier(column.name);
	}
	return result;
}

} // namespace

int64_t ParseSize(const std::string &text) {
	std::string number;
	idx_t pos = 0;
	while (pos < text.size() && (isdigit(static_cast<unsigned char>(text[pos])) || text[pos] == '.')) {
		number += text[pos++];
	}
	auto unit = Lower(text.substr(pos));
	unit.erase(std::remove(unit.begin(), unit.end(), ' '), unit.end());
	if (number.empty()) {
		throw InvalidInputException("Could not parse the size \"" + text + "\"");
	}
	double multiplier = 1;
	if (unit.empty() || unit == "b" || unit == "bytes") {
		multiplier = 1;
	} else if (unit == "kb" || unit == "k") {
		multiplier = 1000;
	} else if (unit == "mb" || unit == "m") {
		multiplier = 1000.0 * 1000;
	} else if (unit == "gb" || unit == "g") {
		multiplier = 1000.0 * 1000 * 1000;
	} else if (unit == "tb" || unit == "t") {
		multiplier = 1000.0 * 1000 * 1000 * 1000;
	} else if (unit == "kib") {
		multiplier = 1024;
	} else if (unit == "mib") {
		multiplier = 1024.0 * 1024;
	} else if (unit == "gib") {
		multiplier = 1024.0 * 1024 * 1024;
	} else if (unit == "tib") {
		multiplier = 1024.0 * 1024 * 1024 * 1024;
	} else {
		throw InvalidInputException("Could not parse the size \"" + text + "\"");
	}
	return static_cast<int64_t>(std::stod(number) * multiplier);
}

namespace {

struct CompactionTable {
	std::shared_ptr<DLSchemaState> schema;
	std::shared_ptr<DLTableState> table;
};

//! The tables a compaction function works on: the one named, or every table
std::vector<CompactionTable> CompactionTables(TableFunction::BindReplaceInput &input, DuckLakeTransaction &transaction,
                                              bool with_table) {
	auto &context = input.GetContext();
	auto &catalog = transaction.GetCatalog(context);
	auto schema_name = NamedArgument(input, "schema");
	std::vector<CompactionTable> result;
	if (with_table) {
		auto table_name = input.GetConstantArgument(1);
		if (table_name.IsNull()) {
			throw BinderException("Table cannot be NULL");
		}
		auto schema = catalog.FindSchema(schema_name.value_or("main"));
		auto table = schema ? catalog.FindTable(*schema, table_name.ToText()) : nullptr;
		if (!table) {
			CheckNotView(catalog, schema.get(), table_name.ToText());
			std::string candidates;
			for (auto &other : catalog.tables) {
				if (!other->dropped && other->name == table_name.ToText()) {
					candidates += (candidates.empty() ? "" : " or ") + other->schema->name + "." + other->name;
				}
			}
			throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG,
			                "Table with name " + table_name.ToText() + " does not exist!" +
			                    (candidates.empty() ? "" : "\nDid you mean \"" + candidates + "\"?"));
		}
		result.push_back({schema, table});
		return result;
	}
	for (auto &table : catalog.tables) {
		if (table->dropped || table->created || (schema_name && table->schema->name != *schema_name)) {
			continue;
		}
		result.push_back({table->schema, table});
	}
	return result;
}

struct CompactionFile {
	int64_t id = 0;
	std::string path;
	int64_t record_count = 0;
	int64_t file_size = 0;
	int64_t row_id_start = 0;
	int64_t begin_snapshot = 0;
	//! The newest snapshot of a row of the file
	int64_t max_snapshot = 0;
	int64_t schema_version = 0;
	int64_t delete_file_id = -1;
	std::string delete_path;
	int64_t delete_count = 0;
	//! Whether the file holds the snapshot and row ids of its rows
	bool has_internal = false;
	int64_t partition_id = -1;
	//! The partition values of the file, as one text: files of different
	//! partitions are not merged
	std::string partition_key;
};

//! The live data files of a table, in row id order
std::vector<CompactionFile> LiveFiles(MetadataWriter &writer, int64_t table_id, const std::string &filter) {
	auto rows = writer.Query("SELECT d.data_file_id, " + FilePathSQL(writer.database.data_path, "d") +
	                         ", d.record_count, d.file_size_bytes, d.row_id_start, d.begin_snapshot, "
	                         "COALESCE(d.partial_max, "
	                         "d.begin_snapshot), (SELECT max(v.schema_version) FROM "
	                         "{METADATA_CATALOG}.ducklake_schema_versions v WHERE "
	                         "v.begin_snapshot <= d.begin_snapshot), del.delete_file_id, CASE WHEN "
	                         "del.path IS NULL THEN NULL ELSE " +
	                         FilePathSQL(writer.database.data_path, "del") +
	                         " END, del.delete_count, d.partial_max IS NOT NULL OR d.row_id_start IS "
	                         "NULL, d.partition_id, (SELECT string_agg(CASE WHEN pv.partition_value "
	                         "IS NULL THEN 'N' "
	                         "ELSE 'V' || length(pv.partition_value) || ':' || pv.partition_value "
	                         "END, ',' ORDER BY "
	                         "pv.partition_key_index) FROM "
	                         "{METADATA_CATALOG}.ducklake_file_partition_value pv WHERE "
	                         "pv.data_file_id = d.data_file_id) FROM "
	                         "{METADATA_CATALOG}.ducklake_data_file d JOIN "
	                         "{METADATA_CATALOG}.ducklake_table t ON t.table_id = d.table_id "
	                         "AND t.end_snapshot IS NULL JOIN {METADATA_CATALOG}.ducklake_schema s ON "
	                         "s.schema_id = t.schema_id AND "
	                         "s.end_snapshot IS NULL LEFT JOIN "
	                         "{METADATA_CATALOG}.ducklake_delete_file del ON del.data_file_id = "
	                         "d.data_file_id AND del.end_snapshot IS NULL LEFT JOIN "
	                         "{METADATA_CATALOG}.ducklake_snapshot sn ON "
	                         "sn.snapshot_id = d.begin_snapshot WHERE d.table_id = " +
	                         std::to_string(table_id) + " AND d.end_snapshot IS NULL" + filter +
	                         " ORDER BY d.row_id_start, d.data_file_id");
	std::vector<CompactionFile> result;
	for (auto &row : rows) {
		CompactionFile file;
		file.id = GetInt(row[0]);
		file.path = GetText(row[1]);
		file.record_count = GetInt(row[2], 0);
		file.file_size = GetInt(row[3], 0);
		file.row_id_start = GetInt(row[4], 0);
		file.begin_snapshot = GetInt(row[5]);
		file.max_snapshot = GetInt(row[6]);
		file.schema_version = GetInt(row[7], 0);
		if (!row[8].IsNull()) {
			file.delete_file_id = GetInt(row[8]);
			file.delete_path = GetText(row[9]);
			file.delete_count = GetInt(row[10], 0);
		}
		file.has_internal = GetText(row[11]) == "true";
		file.partition_id = GetInt(row[12], -1);
		if (!row[13].IsNull()) {
			file.partition_key = GetText(row[13]);
		}
		result.push_back(std::move(file));
	}
	return result;
}

struct CompactionResult {
	std::string schema;
	std::string table;
	int64_t files_processed = 0;
	int64_t files_created = 0;
};

std::string CompactionResultSQL(const std::vector<CompactionResult> &results) {
	std::string values;
	for (auto &result : results) {
		values += std::string(values.empty() ? "" : ", ") + "(" + SQLString(result.schema) + ", " +
		          SQLString(result.table) + ", " + std::to_string(result.files_processed) + "::BIGINT, " +
		          std::to_string(result.files_created) + "::BIGINT)";
	}
	if (values.empty()) {
		return "SELECT NULL::VARCHAR AS schema_name, NULL::VARCHAR AS table_name, "
		       "NULL::BIGINT AS files_processed, "
		       "NULL::BIGINT AS files_created WHERE false";
	}
	return "SELECT * FROM (VALUES " + values + ") t(schema_name, table_name, files_processed, files_created)";
}

//! A new snapshot for the changes of a compaction, which add no data
struct CompactionSnapshot {
	explicit CompactionSnapshot(MetadataWriter &writer) {
		auto rows = writer.Query("SELECT snapshot_id, schema_version, "
		                         "next_catalog_id, next_file_id FROM "
		                         "{METADATA_CATALOG}.ducklake_snapshot ORDER BY "
		                         "snapshot_id DESC LIMIT 1");
		id = GetInt(rows[0][0]) + 1;
		schema_version = GetInt(rows[0][1]);
		next_catalog_id = GetInt(rows[0][2]);
		next_file_id = GetInt(rows[0][3]);
	}
	//! The files this snapshot adds
	std::vector<int64_t> created_files;

	void Write(MetadataWriter &writer) {
		std::string changes_made;
		for (auto &change : changes) {
			changes_made += (changes_made.empty() ? "" : ",") + change;
		}
		writer.Execute("INSERT INTO {METADATA_CATALOG}.ducklake_snapshot VALUES (" + std::to_string(id) + ", NOW(), " +
		               std::to_string(schema_version) + ", " + std::to_string(next_catalog_id) + ", " +
		               std::to_string(next_file_id) +
		               ");\nINSERT INTO {METADATA_CATALOG}.ducklake_snapshot_changes "
		               "VALUES (" +
		               std::to_string(id) + ", " + SQLString(changes_made) + ", NULL, NULL, NULL)");
	}

	int64_t id;
	int64_t schema_version;
	int64_t next_catalog_id;
	int64_t next_file_id;
	std::vector<std::string> changes;
};

struct WrittenFile {
	std::string path;
	int64_t record_count = 0;
	int64_t file_size = 0;
	int64_t footer_size = 0;
};

WrittenFile CopyToFile(const std::function<Rows(const std::string &)> &run, const std::string &query,
                       const std::string &path, const std::string &field_ids) {
	auto rows = run("COPY (" + query + ") TO " + SQLString(path) + " (FORMAT parquet, FIELD_IDS " + field_ids +
	                         ", RETURN_STATS)");
	if (rows.size() != 1) {
		throw InvalidInputException("DuckLake failed to write the compacted file " + path);
	}
	WrittenFile result;
	result.path = path;
	result.record_count = GetInt(rows[0][1], 0);
	result.file_size = GetInt(rows[0][2], 0);
	result.footer_size = GetInt(rows[0][3], 0);
	return result;
}

WrittenFile CopyToFile(MetadataWriter &writer, const std::string &query, const std::string &path,
                       const std::string &field_ids) {
	return CopyToFile([&](const std::string &sql) { return writer.Query(sql); }, query, path, field_ids);
}

std::string StoredPath(const DLTableState &table, const std::string &path, bool &relative) {
	relative = path.rfind(table.path, 0) == 0;
	return relative ? path.substr(table.path.size()) : path;
}

//! The path of a new file compacting `source`: a partitioned file stays in the
//! directory of its partition
std::string CompactedFilePath(const DLTableState &table, const CompactionFile &source) {
	auto directory = table.path;
	if (source.partition_id >= 0) {
		auto slash = source.path.find_last_of("/\\");
		if (slash != std::string::npos) {
			directory = source.path.substr(0, slash + 1);
		}
	}
	return directory + "ducklake-" + GenerateUUID() + ".parquet";
}

//! Registers a compacted file in place of the files it replaces
void AddCompactedFile(MetadataWriter &writer, CompactionSnapshot &snapshot, const DLTableState &table,
                      const WrittenFile &written, int64_t begin_snapshot, std::optional<int64_t> partial_max,
                      int64_t row_id_start, const std::vector<int64_t> &sources, int64_t partition_id = -1) {
	auto file_id = snapshot.next_file_id++;
	snapshot.created_files.push_back(file_id);
	bool relative;
	auto stored = StoredPath(table, written.path, relative);
	auto table_id = std::to_string(table.id);
	writer.Execute("INSERT INTO {METADATA_CATALOG}.ducklake_data_file "
	               "(data_file_id, table_id, begin_snapshot, "
	               "end_snapshot, file_order, path, path_is_relative, "
	               "file_format, record_count, file_size_bytes, "
	               "footer_size, row_id_start, partial_max, partition_id) VALUES (" +
	               std::to_string(file_id) + ", " + table_id + ", " + std::to_string(begin_snapshot) +
	               ", NULL, NULL, " + SQLString(stored) + ", " + (relative ? "true" : "false") + ", 'parquet', " +
	               std::to_string(written.record_count) + ", " + std::to_string(written.file_size) + ", " +
	               std::to_string(written.footer_size) + ", " + std::to_string(row_id_start) + ", " +
	               (partial_max ? std::to_string(*partial_max) : "NULL") + ", " +
	               (partition_id >= 0 ? std::to_string(partition_id) : "NULL") + ")");
	if (partition_id >= 0) {
		// the files merged are of one partition, whose values the compacted file
		// takes
		writer.Execute("INSERT INTO {METADATA_CATALOG}.ducklake_file_partition_value SELECT " +
		               std::to_string(file_id) +
		               ", table_id, partition_key_index, partition_value FROM "
		               "{METADATA_CATALOG}.ducklake_file_partition_value WHERE data_file_id "
		               "= " +
		               std::to_string(sources[0]));
	}
	writer.Execute("INSERT INTO {METADATA_CATALOG}.ducklake_file_column_stats (data_file_id, table_id, column_id, column_size_bytes, value_count, null_count, min_value, max_value, contains_nan, extra_stats) SELECT " +
	               std::to_string(file_id) +
	               ", " + table_id +
	               ", column_id, sum(column_size_bytes), sum(value_count), sum(null_count), "
	               "NULL, NULL, "
	               "bool_or(contains_nan), NULL FROM "
	               "{METADATA_CATALOG}.ducklake_file_column_stats WHERE "
	               "data_file_id IN (" +
	               IdList(sources) + ") GROUP BY column_id");
}

//! Merges runs of adjacent small files of a table into one file each
std::vector<CompactionResult> MergeAdjacentFiles(Context &context, MetadataWriter &writer, CompactionSnapshot &snapshot,
                                                 const CompactionTable &entry, const std::string &filter,
                                                 int64_t &max_files) {
	auto &table = *entry.table;
	std::vector<CompactionResult> results;
	auto target = ParseSize(GetOption(writer, "target_file_size", entry.schema->id, table.id).value_or("512MB"));
	auto files = LiveFiles(writer, table.id, filter);
	// as the original: the candidates are the small files without deletes, by partition, and each run of them grows
	// while that brings its size closer to the target
	std::vector<std::pair<std::pair<int64_t, std::string>, std::vector<CompactionFile>>> candidates;
	for (auto &file : files) {
		if (file.delete_file_id >= 0 || file.file_size >= target) {
			continue;
		}
		auto key = std::make_pair(file.partition_id, file.partition_key);
		auto candidate =
		    std::find_if(candidates.begin(), candidates.end(), [&](const decltype(candidates)::value_type &c) {
			    return c.first == key;
		    });
		if (candidate == candidates.end()) {
			candidates.emplace_back(key, std::vector<CompactionFile>());
			candidate = candidates.end() - 1;
		}
		candidate->second.push_back(file);
	}
	std::vector<std::vector<CompactionFile>> groups;
	for (auto &candidate : candidates) {
		auto &list = candidate.second;
		if (list.size() <= 1) {
			continue;
		}
		for (idx_t start = 0; start < list.size() && max_files > 0; start++) {
			int64_t current = 0;
			idx_t end = start;
			for (; end < list.size(); end++) {
				auto merged = current + list[end].file_size;
				if (current > 0 && std::llabs(merged - target) >= std::llabs(current - target)) {
					break;
				}
				current = merged;
			}
			max_files--;
			if (end - start > 1) {
				auto first = list.begin() + static_cast<int64_t>(start);
				groups.emplace_back(first, list.begin() + static_cast<int64_t>(end));
				start = end - 1;
			}
		}
	}

	auto &factory = context.GetFactory();
	auto schema = MakeReaderSchema(factory, ColumnsWithInternal(table.columns)).ToSQLString();
	auto field_ids = CompactedFieldIds(factory, table.columns, true);
	CreateDirectories(context, table.path);
	for (auto &merge : groups) {
		std::string paths;
		std::string order;
		std::vector<int64_t> sources;
		int64_t begin_snapshot = merge[0].begin_snapshot;
		int64_t max_snapshot = merge[0].max_snapshot;
		for (idx_t i = 0; i < merge.size(); i++) {
			auto &file = merge[i];
			paths += (i == 0 ? "" : ", ") + SQLString(file.path);
			order += std::string(i == 0 ? "" : ", ") + "(" + SQLString(file.path) + ", " +
			         std::to_string(file.begin_snapshot) + ", " + std::to_string(file.row_id_start) + ", " +
			         std::to_string(i) + ")";
			sources.push_back(file.id);
			begin_snapshot = std::min(begin_snapshot, file.begin_snapshot);
			max_snapshot = std::max(max_snapshot, file.max_snapshot);
		}
		auto query = "SELECT " + ColumnList(table.columns, "r") + ", COALESCE(r." + SQLIdentifier(SNAPSHOT_ID_COLUMN) +
		             ", m.snapshot_id) AS " + SQLIdentifier(SNAPSHOT_ID_COLUMN) + ", COALESCE(r." +
		             SQLIdentifier(ROW_ID_COLUMN) + ", m.row_id_start + r.file_row_number) AS " +
		             SQLIdentifier(ROW_ID_COLUMN) + " FROM read_parquet([" + paths + "], schema = " + schema +
		             ", filename = true, file_row_number = true) r JOIN (VALUES " + order +
		             ") m(path, snapshot_id, row_id_start, file_order) ON "
		             "r.filename = m.path ORDER BY " +
		             (table.sort.empty() ? std::string() : SortOrderBy(table.sort) + ", ") +
		             "m.file_order, r.file_row_number";
		int64_t row_id_start = merge[0].row_id_start;
		for (auto &file : merge) {
			row_id_start = std::min(row_id_start, file.row_id_start);
		}
		auto copy = [&](const std::string &sql) {
			if (table.sort.empty()) {
				return writer.Query(sql);
			}
			auto conn = context.ConnectInTransaction();
			return FetchAll(conn.Execute(writer.database.Format(sql)));
		};
		auto written = CopyToFile(copy, query, CompactedFilePath(table, merge[0]), field_ids);
		std::optional<int64_t> partial_max;
		if (max_snapshot != begin_snapshot) {
			partial_max = max_snapshot;
		}
		AddCompactedFile(writer, snapshot, table, written, begin_snapshot, partial_max, row_id_start, sources,
		                 merge[0].partition_id);
		// the compacted file covers every snapshot the files were read at
		Rows scheduled;
		int64_t old_size = 0;
		for (auto &file : merge) {
			std::vector<Value> row;
			row.push_back(Value::Create(factory, file.id));
			row.push_back(Value::Create(factory, varchar_t(file.path)));
			scheduled.push_back(std::move(row));
			old_size += file.file_size;
		}
		for (auto name : {"ducklake_data_file", "ducklake_file_column_stats", "ducklake_file_partition_value"}) {
			writer.Execute(std::string("DELETE FROM {METADATA_CATALOG}.") + name + " WHERE data_file_id IN (" +
			               IdList(sources) + ")");
		}
		ScheduleForDeletion(writer, scheduled);
		writer.Execute("UPDATE {METADATA_CATALOG}.ducklake_table_stats SET "
		               "file_size_bytes = file_size_bytes + " +
		               std::to_string(written.file_size - old_size) + " WHERE table_id = " + std::to_string(table.id));
		CompactionResult result;
		result.schema = entry.schema->name;
		result.table = table.name;
		result.files_processed = static_cast<int64_t>(merge.size());
		result.files_created = 1;
		results.push_back(std::move(result));
	}
	if (!results.empty()) {
		snapshot.changes.push_back("merge_adjacent:" + std::to_string(table.id));
	}
	return results;
}

//! Rewrites the files of a table that have many rows deleted, without them
std::vector<CompactionResult> RewriteDataFiles(Context &context, MetadataWriter &writer, CompactionSnapshot &snapshot,
                                               const CompactionTable &entry, double threshold, int64_t &max_files) {
	auto &table = *entry.table;
	std::vector<CompactionResult> results;
	auto files = LiveFiles(writer, table.id, "");
	auto &factory = context.GetFactory();
	auto schema = MakeReaderSchema(factory, ColumnsWithInternal(table.columns)).ToSQLString();
	auto field_ids = CompactedFieldIds(factory, table.columns, true);
	CreateDirectories(context, table.path);
	auto snap = std::to_string(snapshot.id);
	for (auto &file : files) {
		if (file.delete_file_id < 0 || file.record_count == 0 ||
		    static_cast<double>(file.delete_count) / static_cast<double>(file.record_count) < threshold) {
			continue;
		}
		if (max_files <= 0) {
			break;
		}
		max_files--;
		CompactionResult result;
		result.schema = entry.schema->name;
		result.table = table.name;
		result.files_processed = 1;
		if (file.delete_count < file.record_count) {
			auto query = "SELECT " + ColumnList(table.columns, "r") + ", COALESCE(r." +
			             SQLIdentifier(SNAPSHOT_ID_COLUMN) + ", " + std::to_string(file.begin_snapshot) + ") AS " +
			             SQLIdentifier(SNAPSHOT_ID_COLUMN) + ", COALESCE(r." + SQLIdentifier(ROW_ID_COLUMN) + ", " +
			             std::to_string(file.row_id_start) + " + r.file_row_number) AS " +
			             SQLIdentifier(ROW_ID_COLUMN) + " FROM read_parquet(" + SQLString(file.path) +
			             ", schema = " + schema +
			             ", file_row_number = true) r WHERE r.file_row_number NOT IN (SELECT "
			             "pos FROM read_parquet(" +
			             SQLString(file.delete_path) + ")) ORDER BY r.file_row_number";
			auto written = CopyToFile(writer, query, CompactedFilePath(table, file), field_ids);
			AddCompactedFile(writer, snapshot, table, written, snapshot.id, std::nullopt, file.row_id_start, {file.id},
			                 file.partition_id);
			result.files_created++;
		}
		// the snapshots before keep reading the file with its deletes
		writer.Execute("UPDATE {METADATA_CATALOG}.ducklake_data_file SET end_snapshot = " + snap +
		               " WHERE data_file_id = " + std::to_string(file.id) +
		               ";\nUPDATE {METADATA_CATALOG}.ducklake_delete_file SET end_snapshot "
		               "= " +
		               snap + " WHERE delete_file_id = " + std::to_string(file.delete_file_id));
		results.push_back(std::move(result));
	}
	if (!results.empty()) {
		snapshot.changes.push_back("compacted_table:" + std::to_string(table.id));
	}
	return results;
}

int64_t MaxCompactedFiles(TableFunction::BindReplaceInput &input) {
	auto value = NamedValue(input, "max_compacted_files");
	if (!value) {
		return std::numeric_limits<int64_t>::max();
	}
	auto count = GetInt(*value);
	if (count <= 0) {
		throw BinderException("The max_compacted_files option must be greater than zero.");
	}
	return count;
}

bool AutoCompact(MetadataWriter &writer, const CompactionTable &entry) {
	auto option = GetOption(writer, "auto_compact", entry.schema->id, entry.table->id);
	return !option || Lower(*option) != "false";
}

template <bool WITH_TABLE>
void MergeAdjacentFilesBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	transaction.CheckWritable("merge adjacent files");
	auto max_files = MaxCompactedFiles(input);
	auto min_size = NamedValue(input, "min_file_size");
	auto max_size = NamedValue(input, "max_file_size");
	if (min_size && GetInt(*min_size) < 0) {
		throw BinderException("The min_file_size option must not be negative.");
	}
	if (max_size && GetInt(*max_size) <= 0) {
		throw BinderException("The max_file_size option must be greater than zero.");
	}
	if (min_size && max_size && GetInt(*min_size) >= GetInt(*max_size)) {
		throw BinderException("The min_file_size must be less than max_file_size.");
	}
	CheckNotNull(input, "older_than", "timestamp");
	auto newer_than = NamedValue(input, "newer_than");
	auto older_than = NamedValue(input, "older_than");
	std::string filter;
	if (min_size) {
		filter += " AND d.file_size_bytes >= " + std::to_string(GetInt(*min_size));
	}
	if (max_size) {
		filter += " AND d.file_size_bytes < " + std::to_string(GetInt(*max_size));
	}
	if (newer_than && older_than) {
		auto check = FetchAll(
		    context.Connect().Execute("SELECT " + newer_than->ToSQLString() + " >= " + older_than->ToSQLString()));
		if (GetText(check[0][0]) == "true") {
			throw BinderException("The newer_than option must be less than older_than.");
		}
	}
	if (newer_than) {
		filter += " AND sn.snapshot_time > " + newer_than->ToSQLString();
	}
	if (older_than) {
		filter += " AND sn.snapshot_time < " + older_than->ToSQLString();
	}
	if (!transaction.compacted_files.empty()) {
		// a transaction merges the files it compacted itself once it committed
		std::vector<int64_t> ids(transaction.compacted_files.begin(), transaction.compacted_files.end());
		filter += " AND d.data_file_id NOT IN (" + IdList(ids) + ")";
	}
	auto tables = CompactionTables(input, transaction, WITH_TABLE);
	MetadataWriter writer(context, database);
	CompactionSnapshot snapshot(writer);
	std::vector<CompactionResult> results;
	for (auto &entry : tables) {
		if (!AutoCompact(writer, entry)) {
			continue;
		}
		for (auto &result : MergeAdjacentFiles(context, writer, snapshot, entry, filter, max_files)) {
			results.push_back(std::move(result));
		}
	}
	if (!snapshot.changes.empty()) {
		snapshot.Write(writer);
		writer.Commit();
		transaction.compacted_files.insert(snapshot.created_files.begin(), snapshot.created_files.end());
	}
	input.ReplaceWithQuery(CompactionResultSQL(results));
}

template <bool WITH_TABLE>
void RewriteDataFilesBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	transaction.CheckWritable("rewrite data files");
	auto max_files = MaxCompactedFiles(input);
	auto threshold_value = NamedValue(input, "delete_threshold");
	auto tables = CompactionTables(input, transaction, WITH_TABLE);
	MetadataWriter writer(context, database);
	CompactionSnapshot snapshot(writer);
	std::vector<CompactionResult> results;
	for (auto &entry : tables) {
		if (!AutoCompact(writer, entry)) {
			continue;
		}
		double threshold = 0.95;
		if (threshold_value) {
			threshold = std::stod(threshold_value->ToText());
		} else if (auto option = GetOption(writer, "rewrite_delete_threshold", entry.schema->id, entry.table->id)) {
			threshold = std::stod(*option);
		}
		if (threshold < 0 || threshold > 1) {
			throw BinderException("The delete_threshold must be between 0 and 1");
		}
		for (auto &result : RewriteDataFiles(context, writer, snapshot, entry, threshold, max_files)) {
			results.push_back(std::move(result));
		}
	}
	if (!snapshot.changes.empty()) {
		snapshot.Write(writer);
		writer.Commit();
	}
	input.ReplaceWithQuery(CompactionResultSQL(results));
}

//===--------------------------------------------------------------------===//
// The change feed
//===--------------------------------------------------------------------===//
//! The snapshot a bound of a change feed names: an id, or a time
int64_t ResolveChangeBound(DuckLakeTransaction &transaction, Context &context, const Value &value, bool lower) {
	if (value.IsNull()) {
		throw InvalidInputException("The snapshot bounds of a change feed cannot be NULL");
	}
	auto type = value.GetLogicalType().GetTypeId();
	bool is_time = type == LogicalTypeId::TIMESTAMP_TZ || type == LogicalTypeId::TIMESTAMP ||
	               type == LogicalTypeId::DATE || type == LogicalTypeId::VARCHAR;
	return transaction.ResolveSnapshot(context, is_time ? "timestamp" : "version", value, lower);
}

struct ChangeFeed {
	std::string catalog;
	std::shared_ptr<DLTableState> table;
	int64_t start = 0;
	int64_t end = 0;
};

ChangeFeed BindChangeFeed(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	ChangeFeed result;
	result.catalog = CatalogArgument(input);
	auto &database = DuckLakeDatabase::Find(context, result.catalog);
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	auto schema_name = input.GetConstantArgument(1);
	if (schema_name.IsNull()) {
		throw BinderException("Schema cannot be NULL");
	}
	auto table_name = input.GetConstantArgument(2);
	if (table_name.IsNull()) {
		throw InvalidInputException("The table name cannot be NULL");
	}
	result.start = ResolveChangeBound(transaction, context, input.GetConstantArgument(3), true);
	result.end = ResolveChangeBound(transaction, context, input.GetConstantArgument(4), false);
	auto at = std::max<int64_t>(result.end, 0);
	auto latest = transaction.GetSnapshot(context).id;
	auto &catalog = at >= latest ? transaction.GetCatalog(context) : transaction.GetCatalogAt(context, at);
	auto schema = catalog.FindSchema(schema_name.ToText());
	result.table = schema ? catalog.FindTable(*schema, table_name.ToText()) : nullptr;
	if (!result.table) {
		if (schema && catalog.FindView(*schema, table_name.ToText())) {
			throw InvalidInputException("\"" + table_name.ToText() +
			                            "\" is a View, not a table. Data change feed "
			                            "functions only support tables.");
		}
		throw InvalidInputException("Table with name " + table_name.ToText() + " does not exist!");
	}
	return result;
}

//! The rows of the files of a table, with their snapshot and row ids
std::string FileRowsSQL(Factory &factory, const DLTableState &table, const std::string &files,
                        const std::string &row_filter) {
	auto schema = MakeReaderSchema(factory, ColumnsWithInternal(table.columns)).ToSQLString();
	return "SELECT COALESCE(r." + SQLIdentifier(SNAPSHOT_ID_COLUMN) +
	       ", f.begin_snapshot) AS snapshot_id, COALESCE(r." + SQLIdentifier(ROW_ID_COLUMN) +
	       ", f.row_id_start + r.file_row_number) AS rowid, r.file_row_number, "
	       "f.path, " +
	       ColumnList(table.columns, "r") + " FROM read_parquet(" + files + ", schema = " + schema +
	       ", filename = true, file_row_number = true) r JOIN files f ON f.path "
	       "= r.filename" +
	       row_filter;
}

std::string ChangeColumns(const DLTableState &table, const std::string &alias) {
	return ColumnList(table.columns, alias);
}

//! The inlined rows inserted, or deleted, in the snapshots of a change feed, as SQL selecting snapshot_id, rowid
//! and the columns of the table; empty when the table has no inlined data
std::string InlinedChangesSQL(Context &context, DuckLakeDatabase &database, const ChangeFeed &feed, bool deletions) {
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	auto &table = *feed.table;
	if (table.id < 0) {
		return std::string();
	}
	auto range = std::to_string(feed.start) + " AND " + std::to_string(feed.end);
	std::string result;
	for (auto &inlined : transaction.Query(context, "SELECT table_name, schema_version FROM "
	                                                "{METADATA_CATALOG}.ducklake_inlined_data_tables WHERE table_id = " +
	                                                    std::to_string(table.id) + " ORDER BY schema_version")) {
		std::vector<DLColumn> read_columns;
		auto projection = InlinedProjection([&](const std::string &sql) { return transaction.Query(context, sql); },
		                                    table, GetInt(inlined[1]), read_columns);
		std::string columns;
		for (auto &column : table.columns) {
			std::string stored = "NULL";
			for (auto &read : read_columns) {
				if (read.id == column.id) {
					stored = SQLIdentifier(read.name);
				}
			}
			columns += ", " + stored + "::" + column.DuckDBType() + " AS " + SQLIdentifier(column.name);
		}
		auto snapshot = deletions ? database.InlinedEnd() : database.InlinedBegin();
		result += std::string(result.empty() ? "" : " UNION ALL ") + "SELECT snapshot_id, rowid" + columns +
		          " FROM (SELECT " + projection + snapshot + " AS snapshot_id, " + database.InlinedRowId() +
		          " AS rowid FROM " +
		          database.Format("{METADATA_CATALOG}." + SQLIdentifier(GetText(inlined[0]))) + " WHERE " +
		          snapshot + " BETWEEN " + range + ")";
	}
	return result;
}

//! The rows inserted in the snapshots of a change feed: as SQL selecting
//! snapshot_id, rowid and the columns of the table
std::string InsertionsSQL(Context &context, DuckLakeDatabase &database, const ChangeFeed &feed) {
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	auto range = std::to_string(feed.start) + " AND " + std::to_string(feed.end);
	auto rows = transaction.Query(
	    context, "SELECT " + FilePathSQL(database.data_path, "d") +
	                 ", d.begin_snapshot, d.row_id_start FROM "
	                 "{METADATA_CATALOG}.ducklake_data_file d JOIN " +
	                 LATEST_TABLES + " t ON t.table_id = d.table_id JOIN " + LATEST_SCHEMAS +
	                 " s ON s.schema_id = t.schema_id WHERE d.table_id = " + std::to_string(feed.table->id) +
	                 " AND d.begin_snapshot <= " + std::to_string(feed.end) + " AND COALESCE(d.partial_max, " +
	                 "d.begin_snapshot, d.end_snapshot) >= " + std::to_string(feed.start) + " ORDER BY d.data_file_id");
	auto columns = ChangeColumns(*feed.table, "c");
	auto inlined = InlinedChangesSQL(context, database, feed, false);
	if (rows.empty()) {
		if (!inlined.empty()) {
			return inlined;
		}
		std::string nulls;
		for (auto &column : feed.table->columns) {
			nulls += ", NULL::" + column.DuckDBType() + " AS " + SQLIdentifier(column.name);
		}
		return "SELECT NULL::BIGINT AS snapshot_id, NULL::BIGINT AS rowid" + nulls + " WHERE false";
	}
	std::string paths;
	std::string files;
	for (auto &row : rows) {
		paths += (paths.empty() ? "" : ", ") + SQLString(GetText(row[0]));
		files += std::string(files.empty() ? "" : ", ") + "(" + SQLString(GetText(row[0])) + ", " +
		         std::to_string(GetInt(row[1])) + ", " + std::to_string(GetInt(row[2], 0)) + ")";
	}
	auto source = FileRowsSQL(context.GetFactory(), *feed.table, "[" + paths + "]", "");
	// a rewritten file holds the rows of the file it replaced: they are counted
	// once
	auto result = "WITH files(path, begin_snapshot, row_id_start) AS (VALUES " + files +
	              ") SELECT DISTINCT ON (c.snapshot_id, c.rowid) c.snapshot_id, "
	              "c.rowid, " +
	              columns + " FROM (" + source + ") c WHERE c.snapshot_id BETWEEN " + range;
	if (inlined.empty()) {
		return result;
	}
	return "SELECT * FROM (" + result + ") UNION ALL SELECT * FROM (" + inlined + ")";
}

//! The rows deleted in the snapshots of a change feed, with the values they
//! had
std::string DeletionsSQL(Context &context, DuckLakeDatabase &database, const ChangeFeed &feed) {
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	auto rows = transaction.Query(
	    context, "SELECT " + FilePathSQL(database.data_path, "d") + ", d.begin_snapshot, d.row_id_start, " +
	                 FilePathSQL(database.data_path, "del") + ", del.begin_snapshot, (SELECT " +
	                 FilePathSQL(database.data_path, "p") +
	                 " FROM {METADATA_CATALOG}.ducklake_delete_file p WHERE "
	                 "p.data_file_id = del.data_file_id AND "
	                 "p.end_snapshot = del.begin_snapshot LIMIT 1) FROM "
	                 "{METADATA_CATALOG}.ducklake_delete_file del "
	                 "JOIN {METADATA_CATALOG}.ducklake_data_file d ON "
	                 "d.data_file_id = del.data_file_id JOIN " +
	                 LATEST_TABLES + " t ON t.table_id = d.table_id JOIN " + LATEST_SCHEMAS +
	                 " s ON s.schema_id = t.schema_id WHERE del.table_id = " + std::to_string(feed.table->id) +
	                 " AND del.begin_snapshot BETWEEN " + std::to_string(feed.start) + " AND " +
	                 std::to_string(feed.end) + " ORDER BY del.delete_file_id");
	auto columns = ChangeColumns(*feed.table, "c");
	std::string nulls;
	for (auto &column : feed.table->columns) {
		nulls += ", NULL::" + column.DuckDBType() + " AS " + SQLIdentifier(column.name);
	}
	// a delete of every row left of a file ends the file instead, as the original does: its rows not deleted before
	// are deleted at its end
	auto ended = transaction.Query(
	    context, "SELECT " + FilePathSQL(database.data_path, "d") + ", d.begin_snapshot, d.row_id_start, NULL, " +
	                 "d.end_snapshot, (SELECT " + FilePathSQL(database.data_path, "p") +
	                 " FROM {METADATA_CATALOG}.ducklake_delete_file p WHERE p.data_file_id = d.data_file_id AND "
	                 "p.end_snapshot = d.end_snapshot LIMIT 1) FROM {METADATA_CATALOG}.ducklake_data_file d JOIN " +
	                 LATEST_TABLES + " t ON t.table_id = d.table_id JOIN " + LATEST_SCHEMAS +
	                 " s ON s.schema_id = t.schema_id WHERE d.table_id = " + std::to_string(feed.table->id) +
	                 " AND d.end_snapshot BETWEEN " + std::to_string(feed.start) + " AND " + std::to_string(feed.end) +
	                 " AND NOT EXISTS (SELECT 1 FROM {METADATA_CATALOG}.ducklake_snapshot_changes c WHERE "
	                 "c.snapshot_id = d.end_snapshot AND (c.changes_made LIKE '%compacted_table:%' OR c.changes_made "
	                 "LIKE '%merge_adjacent:%' OR c.changes_made LIKE '%dropped_table:%')) ORDER BY d.data_file_id");
	rows.insert(rows.end(), std::make_move_iterator(ended.begin()), std::make_move_iterator(ended.end()));
	std::string result = InlinedChangesSQL(context, database, feed, true);
	if (rows.empty() && result.empty()) {
		return "SELECT NULL::BIGINT AS snapshot_id, NULL::BIGINT AS rowid" + nulls + " WHERE false";
	}
	auto &factory = context.GetFactory();
	for (auto &row : rows) {
		auto data_path = GetText(row[0]);
		std::string row_filter;
		if (!row[3].IsNull()) {
			std::string positions = "SELECT pos FROM read_parquet(" + SQLString(GetText(row[3])) + ")";
			if (!row[5].IsNull()) {
				positions += " EXCEPT SELECT pos FROM read_parquet(" + SQLString(GetText(row[5])) + ")";
			}
			row_filter = " WHERE r.file_row_number IN (" + positions + ")";
		} else if (!row[5].IsNull()) {
			row_filter =
			    " WHERE r.file_row_number NOT IN (SELECT pos FROM read_parquet(" + SQLString(GetText(row[5])) + "))";
		}
		auto source = FileRowsSQL(factory, *feed.table, SQLString(data_path), row_filter);
		auto files = "(VALUES (" + SQLString(data_path) + ", " + std::to_string(GetInt(row[1])) + ", " +
		             std::to_string(GetInt(row[2], 0)) + "))";
		result += std::string(result.empty() ? "" : " UNION ALL ") + "SELECT " + std::to_string(GetInt(row[4])) +
		          "::BIGINT AS snapshot_id, c.rowid, " + columns +
		          " FROM (WITH files(path, begin_snapshot, "
		          "row_id_start) AS " +
		          files + " " + source + ") c";
	}
	return result;
}

void TableInsertionsBindReplace(TableFunction::BindReplaceInput &input) {
	auto feed = BindChangeFeed(input);
	auto &database = DuckLakeDatabase::Find(input.GetContext(), feed.catalog);
	input.ReplaceWithQuery(InsertionsSQL(input.GetContext(), database, feed));
}

void TableDeletionsBindReplace(TableFunction::BindReplaceInput &input) {
	auto feed = BindChangeFeed(input);
	auto &database = DuckLakeDatabase::Find(input.GetContext(), feed.catalog);
	input.ReplaceWithQuery(DeletionsSQL(input.GetContext(), database, feed));
}

void TableChangesBindReplace(TableFunction::BindReplaceInput &input) {
	auto feed = BindChangeFeed(input);
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, feed.catalog);
	auto insertions = InsertionsSQL(context, database, feed);
	auto deletions = DeletionsSQL(context, database, feed);
	auto i_columns = ChangeColumns(*feed.table, "i");
	auto d_columns = ChangeColumns(*feed.table, "d");
	input.ReplaceWithQuery("WITH ins AS (" + insertions + "), del AS (" + deletions +
	                       ") SELECT i.snapshot_id, i.rowid, CASE WHEN d.rowid IS NOT NULL THEN "
	                       "'update_postimage' ELSE 'insert' END AS "
	                       "change_type, " +
	                       i_columns +
	                       " FROM ins i LEFT JOIN del d ON i.snapshot_id = d.snapshot_id AND "
	                       "i.rowid = d.rowid UNION ALL SELECT "
	                       "d.snapshot_id, d.rowid, CASE WHEN i.rowid IS NOT NULL THEN "
	                       "'update_preimage' ELSE 'delete' END AS "
	                       "change_type, " +
	                       d_columns +
	                       " FROM del d LEFT JOIN ins i ON d.snapshot_id = i.snapshot_id AND "
	                       "d.rowid = i.rowid");
}

//===--------------------------------------------------------------------===//
// ducklake_add_data_files
//===--------------------------------------------------------------------===//
//! An element of the schema of a Parquet file, as parquet_schema() lists it
struct ParquetElement {
	std::string name;
	std::optional<int64_t> field_id;
	std::string repetition;
	std::string converted_type;
	std::string logical_type;
	//! The type the reader reads the element as
	std::string duckdb_type;
	//! The column chunk of a leaf, counting the leaves in order
	int64_t leaf = -1;
	std::vector<ParquetElement> children;
};

ParquetElement ReadParquetElement(const Rows &rows, idx_t &pos, int64_t &next_leaf) {
	auto &row = rows[pos++];
	ParquetElement result;
	result.name = GetText(row[0]);
	if (!row[1].IsNull()) {
		result.field_id = GetInt(row[1]);
	}
	result.repetition = row[2].IsNull() ? std::string() : GetText(row[2]);
	result.converted_type = row[3].IsNull() ? std::string() : GetText(row[3]);
	result.logical_type = row[4].IsNull() ? std::string() : GetText(row[4]);
	result.duckdb_type = row[5].IsNull() ? std::string() : GetText(row[5]);
	auto child_count = row[6].IsNull() ? 0 : GetInt(row[6]);
	if (child_count == 0) {
		result.leaf = next_leaf++;
	}
	for (int64_t i = 0; i < child_count; i++) {
		if (pos >= rows.size()) {
			throw InvalidInputException("child_counts provided by parquet_schema are unaligned");
		}
		result.children.push_back(ReadParquetElement(rows, pos, next_leaf));
	}
	return result;
}

bool StartsWith(const std::string &text, const std::string &prefix) {
	return text.rfind(prefix, 0) == 0;
}

//! The element as the reader sees it: a LIST is a column with its element as the only child, a MAP one with its key
//! and value
ParquetElement ReaderElement(ParquetElement element) {
	auto is_list = element.converted_type == "LIST" || StartsWith(element.logical_type, "ListType");
	auto is_map = element.converted_type == "MAP" || element.converted_type == "MAP_KEY_VALUE" ||
	              StartsWith(element.logical_type, "MapType");
	if (is_list && element.children.size() == 1) {
		auto repeated = element.children[0];
		ParquetElement item;
		if (repeated.children.size() == 1 && repeated.name != "array" && repeated.name != element.name + "_tuple") {
			item = repeated.children[0];
		} else {
			item = repeated;
			item.repetition.clear();
		}
		element.children = {ReaderElement(std::move(item))};
		return element;
	}
	if (is_map && element.children.size() == 1 && element.children[0].children.size() == 2) {
		auto key_value = element.children[0];
		element.children = {ReaderElement(key_value.children[0]), ReaderElement(key_value.children[1])};
		return element;
	}
	if (element.repetition == "REPEATED" && !element.children.empty() && element.converted_type.empty() &&
	    element.children.size() == 1) {
		// a repeated group of one column reads as that column
		auto child = element.children[0];
		child.name = element.name;
		return ReaderElement(std::move(child));
	}
	for (auto &child : element.children) {
		child = ReaderElement(std::move(child));
	}
	return element;
}

std::string JoinTypes(const std::vector<std::string> &types) {
	std::string result;
	for (idx_t i = 0; i < types.size(); i++) {
		result += (i == 0 ? "" : ", ") + types[i];
	}
	return types.size() > 1 ? "one of " + result : result;
}

std::string Upper(std::string text) {
	std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::toupper(c); });
	return text;
}

//! Why a file column of a type cannot be read as a table column of a DuckLake type, or nothing when it can
std::optional<std::string> TypeMismatch(const ParquetElement &element, const DLColumn &column) {
	auto &source = element.duckdb_type;
	auto &type = column.type;
	auto expect = [&](const std::vector<std::string> &accepted) -> std::optional<std::string> {
		for (auto &candidate : accepted) {
			if (Upper(source) == candidate) {
				return std::nullopt;
			}
		}
		return "Expected " + JoinTypes(accepted) + ", found type " + source;
	};
	if (source == "VARIANT" && type != "variant") {
		return "Expected type \"" + column.DuckDBType() +
		       "\" but found a nested VARIANT column, which DuckLake does "
		       "not add";
	}
	if (type == "json") {
		if (source != "JSON") {
			return "Expected type \"JSON\" but found type \"" + source + "\"";
		}
		return std::nullopt;
	}
	if (type == "geometry") {
		if (StartsWith(element.logical_type, "Geography")) {
			return std::string("Expected type \"GEOMETRY\" but found a GEOGRAPHY column, which DuckLake does not "
			                   "support yet");
		}
		if (!StartsWith(source, "GEOMETRY") || !StartsWith(element.logical_type, "Geometry")) {
			return "Expected type \"GEOMETRY\" but found type \"" + (StartsWith(source, "GEOMETRY") ? "BLOB" : source) +
			       "\". Is this a GeoParquet v1.*.* file? DuckLake only supports GEOMETRY types stored in native "
			       "Parquet(V3) format, not GeoParquet(v1.*.*)";
		}
		return std::nullopt;
	}
	static const std::vector<std::string> SIGNED {"TINYINT", "UTINYINT", "SMALLINT", "USMALLINT",
	                                              "INTEGER", "UINTEGER", "BIGINT"};
	static const std::vector<std::string> UNSIGNED {"UTINYINT", "USMALLINT", "UINTEGER", "UBIGINT"};
	auto widening = [&](const std::vector<std::string> &order, idx_t index, idx_t step) {
		std::vector<std::string> accepted;
		for (idx_t i = index + 1; i-- > 0;) {
			if ((index - i) % step == 0 || step == 1) {
				accepted.push_back(order[i]);
			}
		}
		return accepted;
	};
	if (type == "int8" || type == "int16" || type == "int32" || type == "int64") {
		idx_t index = type == "int8" ? 0 : type == "int16" ? 2 : type == "int32" ? 4 : 6;
		std::vector<std::string> accepted;
		for (idx_t i = index + 1; i-- > 0;) {
			accepted.push_back(SIGNED[i]);
		}
		return expect(accepted);
	}
	if (type == "uint8" || type == "uint16" || type == "uint32" || type == "uint64") {
		idx_t index = type == "uint8" ? 0 : type == "uint16" ? 1 : type == "uint32" ? 2 : 3;
		return expect(widening(UNSIGNED, index, 1));
	}
	if (type == "float32") {
		return expect({"FLOAT"});
	}
	if (type == "float64") {
		return expect({"DOUBLE", "FLOAT"});
	}
	if (type == "timestamp" || type == "timestamp_ns") {
		return expect({"TIMESTAMP_NS", "TIMESTAMP", "TIMESTAMP_MS", "TIMESTAMP_S"});
	}
	if (type == "timestamp_ms" || type == "timestamp_s") {
		return expect({"TIMESTAMP", "TIMESTAMP_MS", "TIMESTAMP_S"});
	}
	if (type == "timestamptz") {
		return expect({"TIMESTAMP WITH TIME ZONE", "TIMESTAMP_NS WITH TIME ZONE"});
	}
	if (StartsWith(type, "decimal")) {
		if (!StartsWith(source, "DECIMAL(")) {
			return "Expected type \"DECIMAL\" but found type \"" + source + "\"";
		}
		int source_width = 0, source_scale = 0, width = 0, scale = 0;
		sscanf(source.c_str(), "DECIMAL(%d,%d)", &source_width, &source_scale);
		sscanf(type.c_str(), "decimal(%d,%d)", &width, &scale);
		if (source_scale > scale || source_width > width) {
			return "Incompatible decimal precision/scale - found precision " + std::to_string(source_width) +
			       ", scale " + std::to_string(source_scale) + " - but table is defined with precision " +
			       std::to_string(width) + ", scale " + std::to_string(scale);
		}
		return std::nullopt;
	}
	if (type == "struct" || type == "list" || type == "map") {
		auto matches = type == "struct" ? StartsWith(source, "STRUCT(")
		               : type == "map"  ? StartsWith(source, "MAP(")
		                                : source.size() > 2 && source.substr(source.size() - 2) == "[]";
		if (!matches) {
			return "Expected type \"" + column.DuckDBType() + "\" but found type \"" + source + "\"";
		}
		return std::nullopt;
	}
	auto expected = column.DuckDBType();
	if (Upper(source) == Upper(expected)) {
		return std::nullopt;
	}
	return "Expected " + expected + ", found type " + source;
}

//! A table column that a column of an added file is read as
struct AddedColumn {
	std::vector<std::string> path;
	const DLColumn *column;
	const ParquetElement *element;
};

class AddFilesMapper {
public:
	AddFilesMapper(const DLTableState &table, const std::string &path, bool allow_missing, bool ignore_extra,
	               const std::map<std::string, std::string> &hive_partitions,
	               const std::map<int64_t, std::string> &identity_keys)
	    : table(table), path(path), allow_missing(allow_missing), ignore_extra(ignore_extra),
	      hive_partitions(hive_partitions), identity_keys(identity_keys) {
		CollectIds(table.columns);
	}

	//! The top-level columns read from a hive partition of the path, with their key
	std::vector<std::pair<const DLColumn *, std::string>> hive_columns;

	void MapColumns(const std::vector<ParquetElement> &elements, const std::vector<DLColumn> &columns,
	                const std::vector<std::string> &parent) {
		std::set<const DLColumn *> found;
		for (auto &element : elements) {
			if (parent.empty() && StartsWith(element.name, "_ducklake_internal_")) {
				continue;
			}
			auto column = std::find_if(columns.begin(), columns.end(),
			                           [&](const DLColumn &c) { return Lower(c.name) == Lower(element.name); });
			if (column == columns.end()) {
				if (ignore_extra) {
					continue;
				}
				throw InvalidInputException("Column \"" + Prefix(parent) + element.name + "\" exists in file \"" +
				                            path + "\" but was not found in table \"" + table.name +
				                            "\"\n* Set ignore_extra_columns => true to add the file anyway");
			}
			found.insert(&*column);
			if (!TryMapHive(*column, parent)) {
				MapColumn(element, *column, parent);
			}
		}
		for (auto &column : columns) {
			if (found.count(&column) || TryMapHive(column, parent)) {
				continue;
			}
			if (!allow_missing) {
				throw InvalidInputException("Column \"" + Prefix(parent) + column.name + "\" exists in table \"" +
				                            table.name + "\" but was not found in file \"" + path +
				                            "\"\n* Set allow_missing => true to allow missing fields and columns");
			}
		}
	}

	std::vector<AddedColumn> mapped;

private:
	//! Hive partitions only name top-level columns: by their name, or by the key of their identity partition
	bool TryMapHive(const DLColumn &column, const std::vector<std::string> &parent) {
		if (!parent.empty()) {
			return false;
		}
		auto identity = identity_keys.find(column.id);
		auto key = identity == identity_keys.end() ? column.name : identity->second;
		if (!hive_partitions.count(key)) {
			return false;
		}
		if (!column.children.empty()) {
			throw InvalidInputException("Type \"" + column.DuckDBType() + "\" is not supported for hive partitioning");
		}
		hive_columns.emplace_back(&column, key);
		return true;
	}

	void MapColumn(const ParquetElement &element, const DLColumn &column, const std::vector<std::string> &parent) {
		auto column_path = parent;
		column_path.push_back(element.name);
		if (element.field_id && !live_ids.count(*element.field_id)) {
			std::string full_name;
			for (auto &component : column_path) {
				full_name += (full_name.empty() ? "" : ".") + component;
			}
			throw InvalidInputException("Parquet field ID mismatch for column \"" + full_name + "\" in file \"" + path +
			                            "\": field ID " + std::to_string(*element.field_id) +
			                            " is not a live field in table \"" + table.name + "\"");
		}
		auto mismatch = TypeMismatch(element, column);
		if (mismatch) {
			throw InvalidInputException("Failed to map column \"" + Prefix(parent) + element.name + "\" from file \"" +
			                            path + "\" to the column in table \"" + table.name + "\"\n* " + *mismatch);
		}
		mapped.push_back({column_path, &column, &element});
		if (column.type == "struct") {
			MapColumns(element.children, column.children, column_path);
		} else if ((column.type == "list" && element.children.size() == 1 && column.children.size() == 1) ||
		           (column.type == "map" && element.children.size() == 2 && column.children.size() == 2)) {
			for (idx_t i = 0; i < element.children.size(); i++) {
				MapColumn(element.children[i], column.children[i], column_path);
			}
		}
	}

	static std::string Prefix(const std::vector<std::string> &parent) {
		std::string result;
		for (auto &component : parent) {
			result += component + ".";
		}
		return result;
	}

	void CollectIds(const std::vector<DLColumn> &columns) {
		for (auto &column : columns) {
			live_ids.insert(column.id);
			CollectIds(column.children);
		}
	}

	const DLTableState &table;
	const std::string &path;
	bool allow_missing;
	bool ignore_extra;
	const std::map<std::string, std::string> &hive_partitions;
	const std::map<int64_t, std::string> &identity_keys;
	std::set<int64_t> live_ids;
};

//! The value of a hive partition cast to a type, as text; nothing for NULL
std::optional<std::string> CastHiveValue(Connection &conn, const std::string &key, const std::optional<std::string> &value,
                                         const std::string &type) {
	if (!value) {
		return std::nullopt;
	}
	auto rows = FetchAll(conn.Execute("SELECT TRY_CAST(" + SQLString(*value) + " AS " + type + ")::VARCHAR"));
	if (rows.empty() || rows[0][0].IsNull()) {
		throw InvalidInputException("Unable to cast '" + *value + "' (from hive partition column '" + Upper(key) +
		                            "') to: '" + type + "'");
	}
	return GetText(rows[0][0]);
}

DLFile AddedFile(Connection &conn, const DLTableState &table, const std::string &path, bool allow_missing,
                 bool ignore_extra, bool exactness, bool hive_partitioning) {
	DLFile file;
	file.path = path;
	file.external = true;
	auto metadata = FetchAll(conn.Execute("SELECT num_rows, file_size_bytes, footer_size, num_row_groups FROM "
	                                      "parquet_file_metadata(" +
	                                      SQLString(path) + ")"));
	if (metadata.empty()) {
		throw InvalidInputException("Failed to add data files: \"" + path + "\" is not a Parquet file");
	}
	file.record_count = GetInt(metadata[0][0], 0);
	file.file_size = GetInt(metadata[0][1], 0);
	file.footer_size = GetInt(metadata[0][2], 0);
	file.row_group_count = GetInt(metadata[0][3], -1);
	auto schema_rows = FetchAll(conn.Execute("SELECT name, field_id, repetition_type, converted_type, logical_type, "
	                                         "duckdb_type, num_children FROM parquet_schema(" +
	                                         SQLString(path) + ") ORDER BY column_id"));
	if (schema_rows.empty()) {
		throw InvalidInputException("Failed to add data files: \"" + path + "\" has no schema");
	}
	idx_t pos = 0;
	int64_t next_leaf = 0;
	auto root = ReadParquetElement(schema_rows, pos, next_leaf);
	for (auto &child : root.children) {
		child = ReaderElement(std::move(child));
	}
	std::map<std::string, std::string> hive_partitions;
	if (hive_partitioning) {
		hive_partitions = ParseHivePartitions(path);
	}
	std::vector<std::string> key_names;
	std::map<int64_t, std::string> identity_keys;
	if (!table.partition.empty()) {
		key_names = PartitionKeyNames(table.partition, table.columns);
		for (idx_t i = 0; i < table.partition.size(); i++) {
			if (table.partition[i].transform == "identity") {
				identity_keys.emplace(table.partition[i].column_id, key_names[i]);
			}
		}
	}
	AddFilesMapper mapper(table, path, allow_missing, ignore_extra, hive_partitions, identity_keys);
	mapper.MapColumns(root.children, table.columns, {});
	// a column read from a hive partition has one value in every row
	std::map<int64_t, std::optional<std::string>> hive_values;
	for (auto &entry : mapper.hive_columns) {
		auto &column = *entry.first;
		auto &key = entry.second;
		auto value = CastHiveValue(conn, key, HivePartitionValue(hive_partitions[key], column.type == "varchar"),
		                           column.DuckDBType());
		if (!value && !column.nulls_allowed && file.record_count > 0) {
			throw Exception(DUCKDB_V2_ERROR_DATABASE_CONSTRAINT,
			                "NOT NULL constraint failed: " + table.name + "." + column.name);
		}
		hive_values[column.id] = value;
		file.name_map.emplace_back(std::vector<std::string> {HIVE_NAME_MAP_MARKER, key}, column.id);
	}
	if (!table.partition.empty()) {
		bool invalid = false;
		for (idx_t i = 0; i < table.partition.size() && !invalid; i++) {
			auto &field = table.partition[i];
			auto entry = hive_partitions.find(key_names[i]);
			if (entry == hive_partitions.end()) {
				invalid = true;
				break;
			}
			if (field.transform == "identity") {
				auto value = hive_values.find(field.column_id);
				if (value == hive_values.end()) {
					invalid = true;
					break;
				}
				file.partition_values.push_back(value->second);
				continue;
			}
			auto bucket = StartsWith(field.transform, "bucket(");
			auto value = CastHiveValue(conn, key_names[i], HivePartitionValue(entry->second, false),
			                           bucket ? "INTEGER" : "BIGINT");
			if (bucket && value) {
				auto count = std::stoll(field.transform.substr(7));
				auto number = std::stoll(*value);
				invalid = number < 0 || number >= count;
			}
			file.partition_values.push_back(value);
		}
		if (invalid) {
			throw InvalidInputException("File \"" + path +
			                            "\" contains an invalid partition value for the table configuration.");
		}
		file.partition_id = table.WritePartitionId();
	}
	// the statistics of the leaves, combined over the row groups
	std::string stats_sql;
	std::vector<const AddedColumn *> leaves;
	for (auto &added : mapper.mapped) {
		file.name_map.emplace_back(added.path, added.column->id);
		if (added.element->leaf < 0 || !added.column->children.empty()) {
			continue;
		}
		auto type = added.column->DuckDBType();
		auto filter = " FILTER (WHERE column_id = " + std::to_string(added.element->leaf) + ")";
		// a catalog that records exactness keeps truncated bounds, flagged; an older one only exact ones
		auto bound = [&](const std::string &agg, const std::string &field, const std::string &exact) {
			auto condition = exactness ? field + " IS NOT NULL" : field + " IS NOT NULL AND " + exact + " IS NOT false";
			return "CASE WHEN bool_and(" + condition + ")" + filter + " THEN " + agg + "(TRY_CAST(" + field + " AS " +
			       type + "))" + filter + "::VARCHAR END";
		};
		// the exactness of the row group that attains the bound
		auto attained = [&](const std::string &agg, const std::string &field, const std::string &exact) {
			return agg + "(" + exact + " IS NOT false, TRY_CAST(" + field + " AS " + type + "))" + filter;
		};
		stats_sql += std::string(leaves.empty() ? "" : ", ") + "sum(stats_null_count)" + filter + ", count(*)" +
		             filter + " = count(stats_null_count)" + filter + ", sum(num_values)" + filter +
		             ", sum(total_compressed_size)" + filter + ", " + bound("min", "stats_min_value", "min_is_exact") +
		             ", " + bound("max", "stats_max_value", "max_is_exact") + ", bool_or(stats_nan_count > 0)" + filter +
		             ", " + attained("arg_min", "stats_min_value", "min_is_exact") + ", " +
		             attained("arg_max", "stats_max_value", "max_is_exact");
		leaves.push_back(&added);
	}
	if (!leaves.empty() && file.record_count > 0) {
		auto stats = FetchAll(conn.Execute("SELECT " + stats_sql + " FROM parquet_metadata(" + SQLString(path) + ")"));
		for (idx_t i = 0; i < leaves.size(); i++) {
			auto &column = *leaves[i]->column;
			auto row = &stats[0][i * 9];
			auto &values = file.column_statistics[column.id];
			bool has_null_count = !row[0].IsNull() && GetText(row[1]) == "true";
			if (has_null_count) {
				values["null_count"] = GetText(row[0]);
				if (!column.nulls_allowed && GetInt(row[0]) > 0) {
					throw Exception(DUCKDB_V2_ERROR_DATABASE_CONSTRAINT,
					                "NOT NULL constraint failed: " + table.name + "." + column.name);
				}
			}
			if (!row[2].IsNull()) {
				values["num_values"] = GetText(row[2]);
			}
			if (!row[3].IsNull()) {
				values["column_size_bytes"] = GetText(row[3]);
			}
			if (!row[4].IsNull()) {
				values["min"] = GetText(row[4]);
			}
			if (!row[5].IsNull()) {
				values["max"] = GetText(row[5]);
			}
			if (!row[6].IsNull()) {
				values["contains_nan"] = GetText(row[6]);
			}
			if (exactness && !row[4].IsNull() && !row[7].IsNull()) {
				values["min_is_exact"] = GetText(row[7]);
			}
			if (exactness && !row[5].IsNull() && !row[8].IsNull()) {
				values["max_is_exact"] = GetText(row[8]);
			}
		}
	}
	for (auto &entry : hive_values) {
		auto &values = file.column_statistics[entry.first];
		values.clear();
		values["num_values"] = std::to_string(file.record_count);
		values["null_count"] = entry.second ? "0" : std::to_string(file.record_count);
		if (entry.second) {
			values["min"] = *entry.second;
			values["max"] = *entry.second;
		}
	}
	// a NOT NULL column the footer has no null count for is read
	for (auto &added : mapper.mapped) {
		if (added.path.size() != 1 || added.column->nulls_allowed) {
			continue;
		}
		auto stats = file.column_statistics.find(added.column->id);
		if (stats != file.column_statistics.end() && stats->second.count("null_count")) {
			continue;
		}
		auto nulls = FetchAll(conn.Execute("SELECT count(*) FROM read_parquet(" + SQLString(path) + ") WHERE " +
		                                   SQLIdentifier(added.path[0]) + " IS NULL"));
		if (GetInt(nulls[0][0], 0) > 0) {
			throw Exception(DUCKDB_V2_ERROR_DATABASE_CONSTRAINT,
			                "NOT NULL constraint failed: " + table.name + "." + added.column->name);
		}
	}
	// a table column the file lacks reads as its initial default
	return file;
}

void AddDataFilesBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto table_name = input.GetConstantArgument(1);
	if (table_name.IsNull()) {
		throw InvalidInputException("Table name cannot be NULL");
	}
	auto file_list = input.GetConstantArgument(2);
	if (file_list.IsNull()) {
		throw InvalidInputException("File list cannot be NULL");
	}
	std::vector<std::string> globs;
	auto list_type = file_list.GetLogicalType();
	if (list_type.GetTypeId() == LogicalTypeId::VARCHAR) {
		globs.push_back(file_list.ToText());
	} else if (list_type.GetTypeId() == LogicalTypeId::LIST &&
	           list_type.GetListChildType().GetTypeId() == LogicalTypeId::VARCHAR) {
		for (idx_t i = 0; i < file_list.GetChildCount(); i++) {
			globs.push_back(file_list.GetChild(i).ToText());
		}
	} else {
		throw InvalidInputException("File list must be a string or a list of strings");
	}
	CheckNotNull(input, "allow_missing", "boolean");
	CheckNotNull(input, "ignore_extra_columns", "boolean");
	CheckNotNull(input, "hive_partitioning", "boolean");
	auto allow_missing = NamedBool(input, "allow_missing");
	auto ignore_extra = NamedBool(input, "ignore_extra_columns");
	auto hive_partitioning = NamedBool(input, "hive_partitioning");
	auto &transaction = database.GetTransaction(context, true).Cast<DuckLakeTransaction>();
	transaction.CheckWritable("add data files");
	auto &catalog = transaction.GetCatalog(context);
	auto schema_name = NamedArgument(input, "schema");
	auto schema = catalog.FindSchema(schema_name.value_or("main"));
	auto table = schema ? catalog.FindTable(*schema, table_name.ToText()) : nullptr;
	if (!table) {
		CheckNotView(catalog, schema.get(), table_name.ToText());
		std::string candidates;
		for (auto &other : catalog.tables) {
			if (!other->dropped && Lower(other->name) == Lower(table_name.ToText())) {
				candidates += (candidates.empty() ? "" : " or ") + other->schema->name + "." + other->name;
			}
		}
		throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG,
		                "Table with name " + table_name.ToText() + " does not exist!" +
		                    (candidates.empty() ? "" : "\nDid you mean \"" + candidates + "\"?"));
	}
	auto conn = context.Connect();
	std::vector<DLFile> files;
	std::set<std::string> seen;
	for (auto &glob : globs) {
		auto paths = FetchAll(conn.Execute("SELECT file FROM glob(" + SQLString(glob) + ") ORDER BY file"));
		if (paths.empty()) {
			throw IOException("No files found that match the pattern \"" + glob + "\"");
		}
		for (auto &path : paths) {
			auto file_path = GetText(path[0]);
			if (!seen.insert(file_path).second) {
				continue;
			}
			files.push_back(AddedFile(conn, *table, file_path, allow_missing, ignore_extra, database.SupportsV1_1(),
			                          hive_partitioning));
		}
	}
	{
		std::lock_guard<std::mutex> guard(transaction.lock);
		for (auto &file : files) {
			transaction.NoteWrittenFile(file.path);
			if (file.record_count > 0) {
				table->new_files.push_back(std::move(file));
			}
		}
	}
	input.ReplaceWithQuery("SELECT NULL::VARCHAR AS filename WHERE false");
}

//! Writes the live inlined rows of tables to data files, which keep the row id and snapshot of each row, and
//! deletes them from the inlined data tables
void FlushInlinedDataBindReplace(TableFunction::BindReplaceInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto &database = DuckLakeDatabase::Find(context, CatalogArgument(input));
	auto &transaction = database.GetTransaction(context, false).Cast<DuckLakeTransaction>();
	transaction.CheckWritable("flush inlined data");
	auto schema_name = NamedArgument(input, "schema_name");
	auto table_name = NamedArgument(input, "table_name");
	if (table_name && !schema_name) {
		schema_name = "main";
	}
	auto &catalog = transaction.GetCatalog(context);
	std::vector<std::shared_ptr<DLTableState>> tables;
	for (auto &table : catalog.tables) {
		if (table->dropped || table->created || (schema_name && table->schema->name != *schema_name) ||
		    (table_name && table->name != *table_name)) {
			continue;
		}
		tables.push_back(table);
	}
	if (table_name && tables.empty()) {
		auto schema = catalog.FindSchema(schema_name.value_or("main"));
		CheckNotView(catalog, schema.get(), *table_name);
		throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG, "Table with name " + *table_name + " does not exist!");
	}
	MetadataWriter writer(context, database);
	CompactionSnapshot snapshot(writer);
	std::string values;
	for (auto &table : tables) {
		if (!table_name && !AutoCompact(writer, CompactionTable {table->schema, table})) {
			continue;
		}
		auto table_id = std::to_string(table->id);
		int64_t flushed = 0;
		auto inlined_tables = writer.Query("SELECT table_name, schema_version FROM "
		                                   "{METADATA_CATALOG}.ducklake_inlined_data_tables WHERE table_id = " +
		                                   table_id + " ORDER BY schema_version");
		auto latest_version = inlined_tables.empty() ? -1 : GetInt(inlined_tables.back()[1]);
		for (auto &inlined : inlined_tables) {
			auto name = SQLIdentifier(GetText(inlined[0]));
			// rows the calling transaction deletes stay inlined, for its commit to end them
			std::string live_filter = " WHERE {INLINED_END} IS NULL";
			auto deleted = table->inlined_deletes.find(GetText(inlined[0]));
			if (deleted != table->inlined_deletes.end() && !deleted->second.empty()) {
				std::string ids;
				for (auto id : deleted->second) {
					ids += (ids.empty() ? "" : ", ") + std::to_string(id);
				}
				live_filter += " AND {INLINED_ROW_ID} NOT IN (" + ids + ")";
			}
			auto live = writer.Query("SELECT count(*), min({INLINED_BEGIN}), max({INLINED_BEGIN}), min({INLINED_ROW_ID}) "
			                         "FROM "
			                         "{METADATA_CATALOG}." +
			                         name + live_filter);
			auto count = live.empty() ? 0 : GetInt(live[0][0], 0);
			if (count == 0) {
				continue;
			}
			std::vector<DLColumn> read_columns;
			auto projection = InlinedProjection([&](const std::string &sql) { return writer.Query(sql); }, *table,
			                                    GetInt(inlined[1]), read_columns);
			auto order = table->sort.empty() ? std::string(SQLIdentifier(ROW_ID_COLUMN)) : SortOrderBy(table->sort);
			// a partitioned table gets a file per partition, as an insert writes them
			std::string key_select;
			std::string partition_by;
			std::vector<std::string> key_names;
			bool any_identity = false;
			if (!table->partition.empty() && table->partition_id >= 0) {
				auto names = PartitionKeyNames(table->partition, table->columns);
				for (idx_t i = 0; i < table->partition.size(); i++) {
					auto &field = table->partition[i];
					auto source = std::find_if(read_columns.begin(), read_columns.end(),
					                           [&](const DLColumn &column) { return column.id == field.column_id; });
					if (source == read_columns.end()) {
						key_names.clear();
						break;
					}
					key_names.push_back(names[i]);
					partition_by += (partition_by.empty() ? "" : ", ") + SQLIdentifier(names[i]);
					if (field.transform == "identity" && Lower(source->name) == Lower(names[i])) {
						any_identity = true;
					} else {
						key_select += ", " + PartitionKeyExpression(field, *source) + " AS " + SQLIdentifier(names[i]);
					}
				}
			}
			auto query = "SELECT * FROM (SELECT " + projection + "{INLINED_ROW_ID} AS " + SQLIdentifier(ROW_ID_COLUMN) +
			             ", {INLINED_BEGIN} AS " + SQLIdentifier(SNAPSHOT_ID_COLUMN) +
			             (key_names.empty() ? std::string() : key_select) + " FROM {METADATA_CATALOG}." + name +
			             live_filter + ") ORDER BY " + order;
			CreateDirectories(context, table->path);
			auto field_ids = InlinedFieldIds(factory, read_columns, true, true);
			// a sort expression may use a macro of the calling transaction, which only its connection sees
			auto copy = [&](const std::string &sql) {
				if (table->sort.empty()) {
					return writer.Query(sql);
				}
				auto conn = context.ConnectInTransaction();
				return FetchAll(conn.Execute(database.Format(sql)));
			};
			std::vector<std::pair<WrittenFile, std::vector<std::optional<std::string>>>> files;
			if (key_names.empty()) {
				auto path = table->path + "ducklake-" + GenerateUUID() + ".parquet";
				files.emplace_back(CopyToFile(copy, query, path, field_ids), std::vector<std::optional<std::string>>());
			} else {
				auto rows = copy("COPY (" + query + ") TO " + SQLString(table->path) +
				                         " (FORMAT parquet, FIELD_IDS " + field_ids + ", PARTITION_BY (" +
				                         partition_by + "), WRITE_PARTITION_COLUMNS " +
				                         (any_identity ? "true" : "false") +
				                         ", FILENAME_PATTERN 'ducklake-{uuid}', OVERWRITE_OR_IGNORE true, RETURN_STATS)");
				for (auto &row : rows) {
					WrittenFile written;
					written.path = GetText(row[0]);
					written.record_count = GetInt(row[1], 0);
					written.file_size = GetInt(row[2], 0);
					written.footer_size = GetInt(row[3], 0);
					// the value of each key, from the hive path of the file
					std::vector<std::optional<std::string>> values;
					for (auto &key : key_names) {
						std::optional<std::string> value;
						auto marker = "/" + key + "=";
						auto pos = written.path.rfind(marker);
						if (pos != std::string::npos) {
							auto start = pos + marker.size();
							auto text = written.path.substr(start, written.path.find('/', start) - start);
							std::string decoded;
							for (idx_t c = 0; c < text.size(); c++) {
								if (text[c] == '%' && c + 2 < text.size()) {
									decoded += static_cast<char>(std::stoi(text.substr(c + 1, 2), nullptr, 16));
									c += 2;
								} else {
									decoded += text[c];
								}
							}
							if (decoded != "NULL") {
								value = decoded;
							}
						}
						values.push_back(value);
					}
					files.emplace_back(written, values);
				}
			}
			for (auto &entry : files) {
				auto &written = entry.first;
				if (written.record_count == 0) {
					continue;
				}
				auto file_stats = writer.Query("SELECT min(" + SQLIdentifier(SNAPSHOT_ID_COLUMN) + "), max(" +
				                               SQLIdentifier(SNAPSHOT_ID_COLUMN) + "), min(" +
				                               SQLIdentifier(ROW_ID_COLUMN) + ") FROM read_parquet(" +
				                               SQLString(written.path) + ")");
				auto file_id = snapshot.next_file_id++;
				bool relative;
				auto stored = StoredPath(*table, written.path, relative);
				auto partition_id = entry.second.empty() ? std::string("NULL") : std::to_string(table->partition_id);
				std::string sql = "INSERT INTO {METADATA_CATALOG}.ducklake_data_file (data_file_id, table_id, "
				                  "begin_snapshot, end_snapshot, file_order, path, path_is_relative, file_format, "
				                  "record_count, file_size_bytes, footer_size, row_id_start, partial_max, partition_id) "
				                  "VALUES (" +
				                  std::to_string(file_id) + ", " + table_id + ", " +
				                  std::to_string(GetInt(file_stats[0][0])) + ", NULL, NULL, " + SQLString(stored) + ", " +
				                  (relative ? "true" : "false") + ", 'parquet', " +
				                  std::to_string(written.record_count) + ", " + std::to_string(written.file_size) +
				                  ", " + std::to_string(written.footer_size) + ", " +
				                  std::to_string(GetInt(file_stats[0][2])) + ", " +
				                  std::to_string(GetInt(file_stats[0][1])) + ", " + partition_id + ");\n";
				for (idx_t i = 0; i < entry.second.size(); i++) {
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_file_partition_value VALUES (" +
					       std::to_string(file_id) + ", " + table_id + ", " + std::to_string(i) + ", " +
					       (entry.second[i] ? SQLString(*entry.second[i]) : std::string("NULL")) + ");\n";
				}
				sql += "UPDATE {METADATA_CATALOG}.ducklake_table_stats SET file_size_bytes = file_size_bytes + " +
				       std::to_string(written.file_size) + " WHERE table_id = " + table_id;
				writer.Execute(sql);
			}
			writer.Execute("DELETE FROM {METADATA_CATALOG}." + name + live_filter);
			flushed += count;
			// like the original, an emptied inlined data table of an older schema version is dropped
			if (GetInt(inlined[1]) != latest_version &&
			    writer.Query("SELECT 1 FROM {METADATA_CATALOG}." + name + " LIMIT 1").empty()) {
				writer.Execute("DELETE FROM {METADATA_CATALOG}.ducklake_inlined_data_tables WHERE table_id = " +
				               table_id + " AND schema_version = " + std::to_string(GetInt(inlined[1])) +
				               ";\nDROP TABLE IF EXISTS {METADATA_CATALOG}." + name);
			}
		}
		if (flushed == 0) {
			continue;
		}
		snapshot.changes.push_back("flushed_inlined:" + table_id);
		transaction.flushed_tables.insert(table->id);
		values += std::string(values.empty() ? "" : ", ") + "(" + SQLString(table->schema->name) + ", " +
		          SQLString(table->name) + ", " + std::to_string(flushed) + "::BIGINT)";
	}
	if (!snapshot.changes.empty()) {
		snapshot.Write(writer);
		writer.Commit();
	}
	if (values.empty()) {
		input.ReplaceWithQuery("SELECT NULL::VARCHAR AS schema_name, NULL::VARCHAR AS table_name, NULL::BIGINT AS "
		                       "rows_flushed WHERE false");
		return;
	}
	input.ReplaceWithQuery("SELECT * FROM (VALUES " + values + ") t(schema_name, table_name, rows_flushed)");
}

} // namespace

void RegisterMaintenanceFunctions(Extension &extension, Factory &factory) {
	RegisterBindReplace(extension, factory, "ducklake_expire_snapshots", ExpireSnapshotsBindReplace, 1,
	                    {"older_than TIMESTAMPTZ=-infinity", "versions BIGINT[]", "dry_run BOOLEAN=false"});
	RegisterBindReplace(extension, factory, "ducklake_cleanup_old_files", CleanupOldFilesBindReplace, 1,
	                    {"older_than TIMESTAMPTZ=-infinity", "cleanup_all BOOLEAN=false", "dry_run BOOLEAN=false"});
	RegisterBindReplace(extension, factory, "ducklake_set_commit_message", SetCommitMessageBindReplace, 3,
	                    {"extra_info"});
	RegisterBindReplace(extension, factory, "ducklake_delete_orphaned_files", DeleteOrphanedFilesBindReplace, 1,
	                    {"older_than TIMESTAMPTZ=-infinity", "cleanup_all BOOLEAN=false", "dry_run BOOLEAN=false"});
	const std::vector<std::string> merge_options {"min_file_size BIGINT",
	                                              "max_file_size BIGINT",
	                                              "max_compacted_files BIGINT",
	                                              "newer_than TIMESTAMPTZ",
	                                              "older_than TIMESTAMPTZ=-infinity",
	                                              "schema"};
	RegisterBindReplace(extension, factory, "ducklake_merge_adjacent_files", MergeAdjacentFilesBindReplace<false>, 1,
	                    merge_options);
	RegisterBindReplace(extension, factory, "ducklake_merge_adjacent_files", MergeAdjacentFilesBindReplace<true>, 2,
	                    merge_options);
	const std::vector<std::string> rewrite_options {"delete_threshold DOUBLE", "max_compacted_files BIGINT", "schema"};
	RegisterBindReplace(extension, factory, "ducklake_rewrite_data_files", RewriteDataFilesBindReplace<false>, 1,
	                    rewrite_options);
	RegisterBindReplace(extension, factory, "ducklake_rewrite_data_files", RewriteDataFilesBindReplace<true>, 2,
	                    rewrite_options);
	const std::vector<std::string> change_types {"VARCHAR", "VARCHAR", "VARCHAR", "ANY", "ANY"};
	RegisterBindReplace(extension, factory, "ducklake_table_insertions", TableInsertionsBindReplace, 5, {},
	                    change_types);
	RegisterBindReplace(extension, factory, "ducklake_table_deletions", TableDeletionsBindReplace, 5, {}, change_types);
	RegisterBindReplace(extension, factory, "ducklake_table_changes", TableChangesBindReplace, 5, {}, change_types);
	RegisterBindReplace(extension, factory, "ducklake_flush_inlined_data", FlushInlinedDataBindReplace, 1,
	                    {"schema_name", "table_name"});
	RegisterBindReplace(extension, factory, "ducklake_add_data_files", AddDataFilesBindReplace, 3,
	                    {"schema", "allow_missing BOOLEAN=false", "ignore_extra_columns BOOLEAN=false",
	                     "hive_partitioning BOOLEAN=true"},
	                    {"VARCHAR", "VARCHAR", "ANY"});
}

} // namespace ducklake_v2
