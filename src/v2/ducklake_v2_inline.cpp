#include "ducklake_v2.hpp"

#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

namespace ducklake_v2 {

//===--------------------------------------------------------------------===//
// The inlined file system: in-memory parquet buffers of inlined rows, which
// the scan reads like data files
//===--------------------------------------------------------------------===//
namespace {

struct InlinedBuffer {
	std::string data;
	//! The number of rows, once written
	std::optional<int64_t> row_count;
	//! The statistics the write returned, by column id
	std::map<int64_t, std::map<std::string, std::string>> column_statistics;
};

struct InlinedStore {
	std::mutex lock;
	std::map<std::string, std::shared_ptr<InlinedBuffer>> buffers;
};

InlinedStore &GetStore() {
	// never destroyed: a query may still read a buffer while the process exits
	static auto *store = new InlinedStore();
	return *store;
}

struct InlinedFile : VirtualFile {
	explicit InlinedFile(std::shared_ptr<InlinedBuffer> buffer_p) : buffer(std::move(buffer_p)) {
	}
	std::shared_ptr<InlinedBuffer> buffer;
};

[[noreturn]] void NotFound(const std::string &path) {
	throw FileNotFoundException("IO Error: DuckLake inlined data not found: " + path);
}

std::shared_ptr<InlinedBuffer> FindBuffer(const std::string &path) {
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	auto entry = store.buffers.find(path);
	return entry == store.buffers.end() ? nullptr : entry->second;
}

auto InlinedOpen(VirtualFileSystem::OpenInput &input) -> std::unique_ptr<VirtualFile> {
	auto path = std::string(input.GetPath());
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	auto entry = store.buffers.find(path);
	bool write = input.HasFlag(FileFlags::WRITE) || input.HasFlag(FileFlags::APPEND);
	bool create = input.HasFlag(FileFlags::FILE_CREATE) || input.HasFlag(FileFlags::FILE_CREATE_NEW);
	if (entry == store.buffers.end()) {
		if (!write || !create) {
			NotFound(path);
		}
		entry = store.buffers.emplace(path, std::make_shared<InlinedBuffer>()).first;
	} else if (input.HasFlag(FileFlags::FILE_CREATE_NEW)) {
		entry->second->data.clear();
	}
	return std::unique_ptr<VirtualFile>(new InlinedFile(entry->second));
}

auto InlinedReadAt(VirtualFileSystem::Info &, VirtualFile &file, void *buffer, idx_t size, idx_t location) -> idx_t {
	auto &data = static_cast<InlinedFile &>(file).buffer->data;
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	if (location >= data.size()) {
		return 0;
	}
	auto count = std::min<idx_t>(size, data.size() - location);
	std::memcpy(buffer, data.data() + location, count);
	return count;
}

auto InlinedWriteAt(VirtualFileSystem::Info &, VirtualFile &file, const void *buffer, idx_t size, idx_t location)
    -> idx_t {
	auto &data = static_cast<InlinedFile &>(file).buffer->data;
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	if (data.size() < location + size) {
		data.resize(location + size);
	}
	std::memcpy(&data[location], buffer, size);
	return size;
}

auto InlinedFileStat(VirtualFileSystem::Info &, VirtualFile &file) -> FileMetadata {
	auto &data = static_cast<InlinedFile &>(file).buffer->data;
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	auto metadata = FileMetadata::Create();
	metadata.SetType(FileType::REGULAR).SetSize(data.size());
	return metadata;
}

void InlinedTruncate(VirtualFileSystem::Info &, VirtualFile &file, idx_t size) {
	auto &data = static_cast<InlinedFile &>(file).buffer->data;
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	data.resize(size);
}

auto InlinedStat(VirtualFileSystem::Info &, std::string_view path) -> std::optional<FileMetadata> {
	auto buffer = FindBuffer(std::string(path));
	if (!buffer) {
		return std::nullopt;
	}
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	auto metadata = FileMetadata::Create();
	metadata.SetType(FileType::REGULAR).SetSize(buffer->data.size());
	return metadata;
}

auto InlinedGlob(VirtualFileSystem::Info &, std::string_view pattern) -> FileListing {
	// the buffers are named exactly: a pattern matches only a buffer of that name
	auto listing = FileListing::Create();
	auto buffer = FindBuffer(std::string(pattern));
	if (buffer) {
		auto metadata = FileMetadata::Create();
		listing.AddEntry(pattern, FileType::REGULAR, metadata.SetSize(buffer->data.size()).AsView());
	}
	return listing;
}

auto InlinedList(VirtualFileSystem::Info &, std::string_view) -> FileListing {
	return FileListing::Create();
}

void InlinedRemove(VirtualFileSystem::Info &, std::string_view path) {
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	store.buffers.erase(std::string(path));
}

void InlinedNoOp(VirtualFileSystem::Info &, std::string_view) {
}

void InlinedMove(VirtualFileSystem::Info &, std::string_view source, std::string_view target) {
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	auto entry = store.buffers.find(std::string(source));
	if (entry == store.buffers.end()) {
		NotFound(std::string(source));
	}
	store.buffers[std::string(target)] = entry->second;
	store.buffers.erase(entry);
}

void SetRowCount(const std::string &path, int64_t row_count) {
	auto buffer = FindBuffer(path);
	if (buffer) {
		buffer->row_count = row_count;
	}
}

//! The COPY of a query to a buffer, returning the number of rows written
//! the columns are those the query writes, by whose names the statistics are matched to column ids
int64_t CopyToBuffer(DuckLakeTransaction &transaction, Context &context, const std::string &query,
                     const std::string &path, const std::vector<DLColumn> &written_columns, const std::string &field_ids,
                     const std::string &collection_name = "",
                     const ColumnDataCollection *collection = nullptr,
                     const std::vector<std::string> &collection_columns = {}) {
	auto sql = "COPY (" + query + ") TO " + SQLString(path) + " (FORMAT parquet, FIELD_IDS " + field_ids +
	           ", USE_TMP_FILE false, RETURN_STATS)";
	auto rows = collection ? transaction.QueryWithCollection(context, sql, collection_name, *collection,
	                                                         collection_columns)
	                       : transaction.Query(context, sql);
	if (rows.size() != 1) {
		throw InvalidInputException("DuckLake failed to write inlined rows to " + path);
	}
	auto count = GetInt(rows[0][1], 0);
	SetRowCount(path, count);
	auto buffer = FindBuffer(path);
	if (buffer && rows[0].size() > 4) {
		// the statistics of the rows, as RETURN_STATS gives them for a data file
		std::map<std::string, std::map<std::string, std::string>> statistics;
		auto &columns = rows[0][4];
		if (!columns.IsNull()) {
			for (idx_t i = 0; i + 1 < columns.GetChildCount(); i += 2) {
				auto &column = statistics[columns.GetChild(i).ToText()];
				auto stats = columns.GetChild(i + 1);
				for (idx_t j = 0; !stats.IsNull() && j + 1 < stats.GetChildCount(); j += 2) {
					auto value = stats.GetChild(j + 1);
					if (!value.IsNull()) {
						column[stats.GetChild(j).ToText()] = value.ToText();
					}
				}
			}
		}
		auto &store = GetStore();
		std::lock_guard<std::mutex> guard(store.lock);
		buffer->column_statistics = StatisticsByColumnId(written_columns, statistics);
	}
	return count;
}

} // namespace

std::map<int64_t, std::map<std::string, std::string>> InlinedBufferStatistics(const std::string &path) {
	auto buffer = FindBuffer(path);
	if (!buffer) {
		return {};
	}
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	return buffer->column_statistics;
}

namespace {

bool HasUninlinableType(const DLColumn &column) {
	if (column.type == "geometry" || column.type == "variant") {
		return true;
	}
	for (auto &child : column.children) {
		if (HasUninlinableType(child)) {
			return true;
		}
	}
	return false;
}

std::string IdList(const std::set<int64_t> &ids) {
	std::string result;
	for (auto id : ids) {
		result += (result.empty() ? "" : ", ") + std::to_string(id);
	}
	return result;
}

std::string IdList(const std::vector<int64_t> &ids) {
	std::string result;
	for (auto id : ids) {
		result += (result.empty() ? "" : ", ") + std::to_string(id);
	}
	return result;
}

} // namespace

void RegisterInlinedFileSystem(Extension &extension) {
	VirtualFileSystem vfs;
	vfs.SetName("ducklake_inlined")
	    .AddPrefix(INLINED_PREFIX)
	    .SetFileOpenCallback(InlinedOpen)
	    .SetFileReadAtCallback(InlinedReadAt)
	    .SetFileWriteAtCallback(InlinedWriteAt)
	    .SetFileStatCallback(InlinedFileStat)
	    .SetFileTruncateCallback(InlinedTruncate)
	    .SetStatCallback(InlinedStat)
	    .SetGlobCallback(InlinedGlob)
	    .SetListCallback(InlinedList)
	    .SetRemoveFileCallback(InlinedRemove)
	    .SetCreateDirectoryCallback(InlinedNoOp)
	    .SetRemoveDirectoryCallback(InlinedNoOp)
	    .SetMoveCallback(InlinedMove);
	vfs.Register(extension);
}

bool IsInlinedPath(const std::string &path) {
	return path.rfind(INLINED_PREFIX, 0) == 0;
}

std::string NewInlinedPath(DuckLakeTransaction &transaction, const std::string &name) {
	return std::string(INLINED_PREFIX) + transaction.inlined_key + "/" + GenerateUUID() + "/" + name;
}

void RemoveInlinedBuffers(const std::string &key) {
	auto prefix = std::string(INLINED_PREFIX) + key + "/";
	auto &store = GetStore();
	std::lock_guard<std::mutex> guard(store.lock);
	for (auto entry = store.buffers.lower_bound(prefix);
	     entry != store.buffers.end() && entry->first.compare(0, prefix.size(), prefix) == 0;) {
		entry = store.buffers.erase(entry);
	}
}

std::string InlinedTableName(int64_t table_id, int64_t schema_version) {
	return "ducklake_inlined_data_" + std::to_string(table_id) + "_" + std::to_string(schema_version);
}

//! Whether a column name is one of the metadata columns of inlined data tables, or of the rewritten files
static bool IsInlinedColumnName(const std::string &name, bool prefixed) {
	static const char *const RESERVED[] = {"row_id", "begin_snapshot", "end_snapshot"};
	auto lower = Lower(name);
	if (lower == "_ducklake_internal_snapshot_id" || lower == "_ducklake_internal_row_id") {
		return true;
	}
	for (auto reserved : RESERVED) {
		if (lower == (prefixed ? std::string("_ducklake_") : std::string()) + reserved) {
			return true;
		}
	}
	return false;
}

void CheckReservedColumnName(DuckLakeTransaction &transaction, Context &context, const std::string &name,
                             int64_t schema_id, int64_t table_id) {
	if (transaction.database.SupportsV1_1()) {
		if (Lower(name).rfind("_ducklake_", 0) == 0) {
			throw BinderException("Column name \"" + name +
			                      "\" is reserved by DuckLake for internal use: column names starting with "
			                      "\"_ducklake_\" are not allowed.");
		}
		return;
	}
	if (!IsInlinedColumnName(name, false) ||
	    GetInliningLimit(transaction, context, std::string(), {}, schema_id, table_id, nullptr, false) == 0) {
		return;
	}
	throw BinderException("Column name \"" + name +
	                      "\" is reserved by DuckLake for internal use when data inlining is enabled. If you must use "
	                      "this column name, disable inlining by calling "
	                      "ducklake_set_option('data_inlining_row_limit', 0).");
}

std::string InliningObstacle(const std::vector<DLColumn> &columns, bool prefixed) {
	// the metadata columns of an inlined data table, and those of the database
	static const char *const SYSTEM[] = {"rowid", "oid", "_rowid_"};
	if (columns.size() + 3 > 2000) {
		return "it has more columns than an inlined data table can hold";
	}
	for (auto &column : columns) {
		auto name = Lower(column.name);
		if (IsInlinedColumnName(name, prefixed)) {
			return "column " + SQLIdentifier(column.name) + " has the name of an internal column of inlined data tables";
		}
		for (auto system : SYSTEM) {
			if (name == system) {
				return "column " + SQLIdentifier(column.name) +
				       " has the name of a system column of the metadata database";
			}
		}
		if (HasUninlinableType(column)) {
			return "column " + SQLIdentifier(column.name) + " has type " + column.DuckDBType() +
			       ", which cannot be inlined";
		}
	}
	return std::string();
}

idx_t GetInliningLimit(DuckLakeTransaction &transaction, Context &context, const std::string &table_name,
                       const std::vector<DLColumn> &columns, int64_t schema_id, int64_t table_id,
                       const std::map<std::string, std::optional<std::string>> *pending, bool log_obstacle) {
	// the option as last committed: ducklake.set_option commits on a connection of its own, and takes effect at once
	std::optional<std::string> value;
	if (pending) {
		auto entry = pending->find("data_inlining_row_limit");
		if (entry != pending->end()) {
			value = entry->second;
			if (!value) {
				table_id = -1;
			}
		}
	}
	if (!value) {
		auto conn = context.Connect();
		auto rows = FetchAll(conn.Execute(transaction.database.Format(
		    "SELECT value FROM {METADATA_CATALOG}.ducklake_metadata WHERE key = 'data_inlining_row_limit' AND (scope IS "
		    "NULL OR (scope = 'schema' AND scope_id = " +
		    std::to_string(schema_id) + ") OR (scope = 'table' AND scope_id = " + std::to_string(table_id) +
		    ")) ORDER BY CASE WHEN scope = 'table' THEN 0 WHEN scope = 'schema' THEN 1 ELSE 2 END LIMIT 1")));
		if (!rows.empty() && !rows[0][0].IsNull()) {
			value = GetText(rows[0][0]);
		}
	}
	if (!value) {
		value = transaction.database.attach_inlining_limit;
	}
	int64_t limit = 10;
	if (value) {
		limit = std::stoll(*value);
	} else {
		auto setting = context.GetConfig().TryGetOption("ducklake_default_data_inlining_row_limit");
		if (setting && !setting->value.IsNull()) {
			limit = GetInt(setting->value, 10);
		}
	}
	if (limit <= 0) {
		return 0;
	}
	auto obstacle = InliningObstacle(columns, transaction.database.SupportsV1_1());
	if (!obstacle.empty()) {
		if (log_obstacle) {
			context.Log(LogLevel::LOG_WARNING, "DuckLake writes the rows of table " + SQLIdentifier(table_name) +
			                                       " to files instead of inlining them, because " + obstacle);
		}
		return 0;
	}
	return static_cast<idx_t>(limit);
}

std::string InlinedFieldIds(Factory &factory, const std::vector<DLColumn> &columns, bool row_ids, bool snapshots) {
	std::vector<std::pair<std::string, Value>> field_ids;
	for (auto &column : columns) {
		field_ids.emplace_back(column.name, MakeFieldId(factory, column));
	}
	if (row_ids) {
		field_ids.emplace_back(ROW_ID_COLUMN, Value::Create(factory, static_cast<int32_t>(ROW_ID_FIELD_ID)));
	}
	if (snapshots) {
		field_ids.emplace_back(SNAPSHOT_ID_COLUMN, Value::Create(factory, static_cast<int32_t>(SNAPSHOT_ID_FIELD_ID)));
	}
	return Value::CreateStruct(factory, field_ids).ToSQLString();
}

std::string BufferProjection(const DLFile &file, const std::vector<DLColumn> &columns, bool row_ids) {
	std::string result;
	for (auto &column : columns) {
		std::string expression;
		for (auto &stored : file.inlined_columns) {
			if (stored.id == column.id) {
				expression = SQLIdentifier(stored.name);
				if (stored.DuckDBType() != column.DuckDBType()) {
					expression = "CAST(" + expression + " AS " + column.DuckDBType() + ")";
				}
			}
		}
		if (expression.empty()) {
			// a column added after the rows were inlined
			expression = "CAST(" + (column.initial_default ? SQLString(*column.initial_default) : std::string("NULL")) +
			             " AS " + column.DuckDBType() + ")";
		}
		result += (result.empty() ? "" : ", ") + expression + " AS " + SQLIdentifier(column.name);
	}
	if (row_ids) {
		result += std::string(", ") + (file.inlined_row_ids ? "" : "NULL::BIGINT AS ") + SQLIdentifier(ROW_ID_COLUMN);
	}
	return result;
}

void AddInlinedRows(DuckLakeTransaction &transaction, Context &context, DLTableState &table, const std::string &select,
                    bool row_ids, const ColumnDataCollection *collection) {
	auto &factory = context.GetFactory();
	std::optional<DLFile> existing;
	{
		std::lock_guard<std::mutex> guard(transaction.lock);
		for (auto &file : table.new_files) {
			if (file.inlined) {
				existing = file;
			}
		}
	}
	std::string query = select;
	bool all_row_ids = row_ids;
	if (existing) {
		// the rows the transaction inlined into a table are one buffer, as in the original
		all_row_ids = all_row_ids || existing->inlined_row_ids;
		query = "SELECT * EXCLUDE (__ducklake_order, __ducklake_position) FROM (SELECT " +
		        BufferProjection(*existing, table.columns, all_row_ids) +
		        ", 0 AS __ducklake_order, file_row_number AS __ducklake_position FROM read_parquet(" +
		        SQLString(existing->path) +
		        ", file_row_number = true) UNION ALL BY NAME SELECT *, 1 AS __ducklake_order, row_number() OVER () AS "
		        "__ducklake_position FROM (" +
		        select + ")) ORDER BY __ducklake_order, __ducklake_position";
	}
	std::vector<std::string> names;
	for (auto &column : table.columns) {
		names.push_back(column.name);
	}
	auto path = NewInlinedPath(transaction, INLINED_LOCAL_NAME);
	auto count = CopyToBuffer(transaction, context, query, path, table.columns,
	                          InlinedFieldIds(factory, table.columns, all_row_ids, false),
	                          "__ducklake_inlined_rows", collection, names);
	std::lock_guard<std::mutex> guard(transaction.lock);
	for (auto it = table.new_files.begin(); it != table.new_files.end(); ++it) {
		if (it->inlined) {
			table.new_files.erase(it);
			break;
		}
	}
	if (count == 0) {
		return;
	}
	DLFile file;
	file.path = path;
	file.record_count = count;
	file.inlined = true;
	file.inlined_row_ids = all_row_ids;
	file.inlined_columns = table.columns;
	table.new_files.push_back(std::move(file));
}

namespace {

std::vector<DLColumn> ColumnTree(std::vector<std::pair<int64_t, DLColumn>> &rows, int64_t parent) {
	std::vector<DLColumn> result;
	for (auto &row : rows) {
		if (row.first == parent) {
			auto column = row.second;
			column.children = ColumnTree(rows, column.id);
			result.push_back(std::move(column));
		}
	}
	return result;
}

} // namespace

std::string InlinedProjection(const std::function<std::vector<std::vector<Value>>(const std::string &)> &query,
                              const DLTableState &table, int64_t schema_version, std::vector<DLColumn> &read_columns) {
	// the columns of the inlined data table are those of the table at its schema version, with their field ids, by
	// which the reader matches them to the columns of the table now
	auto rows = query("SELECT c.column_id, c.column_name, c.column_type, c.parent_column FROM "
	                  "{METADATA_CATALOG}.ducklake_column c, (SELECT min(begin_snapshot) AS s FROM "
	                  "{METADATA_CATALOG}.ducklake_schema_versions WHERE schema_version = " +
	                  std::to_string(schema_version) + ") v WHERE c.table_id = " + std::to_string(table.id) +
	                  " AND c.begin_snapshot <= v.s AND (c.end_snapshot IS NULL OR c.end_snapshot > v.s) ORDER BY "
	                  "c.column_order");
	std::vector<std::pair<int64_t, DLColumn>> entries;
	for (auto &row : rows) {
		DLColumn column;
		column.id = GetInt(row[0]);
		column.name = GetText(row[1]);
		column.type = GetText(row[2]);
		entries.emplace_back(GetInt(row[3], -1), std::move(column));
	}
	read_columns = ColumnTree(entries, -1);
	if (read_columns.empty()) {
		read_columns = table.columns;
	}
	std::string projection;
	for (auto &column : read_columns) {
		projection += SQLIdentifier(column.name) + ", ";
	}
	return projection;
}

std::vector<DLFile> GetCommittedInlinedFiles(DuckLakeTransaction &transaction, Context &context, DLTableState &table) {
	std::vector<DLFile> result;
	if (table.id < 0) {
		return result;
	}
	auto &factory = context.GetFactory();
	for (auto &entry : table.inlined_tables) {
		auto &name = entry.second;
		auto path = std::string(INLINED_PREFIX) + transaction.inlined_key + "/" + std::to_string(table.id) + "-" +
		            std::to_string(table.snapshot) + "-" + std::to_string(table.inlined_delete_version) + "/" + name;
		auto buffer = FindBuffer(path);
		int64_t count;
		if (buffer && buffer->row_count) {
			count = *buffer->row_count;
		} else {
			std::vector<DLColumn> read_columns;
			auto projection = InlinedProjection(
			    [&](const std::string &sql) { return transaction.Query(context, sql); }, table, entry.first,
			    read_columns);
			auto snapshot = std::to_string(table.snapshot);
			std::string filter = " WHERE {INLINED_BEGIN} <= " + snapshot +
			                     " AND ({INLINED_END} IS NULL OR {INLINED_END} > " + snapshot + ")";
			auto deleted = table.inlined_deletes.find(name);
			if (deleted != table.inlined_deletes.end() && !deleted->second.empty()) {
				filter += " AND {INLINED_ROW_ID} NOT IN (" + IdList(deleted->second) + ")";
			}
			auto query = "SELECT " + projection + "{INLINED_ROW_ID} AS " + SQLIdentifier(ROW_ID_COLUMN) +
			             ", {INLINED_BEGIN} AS " + SQLIdentifier(SNAPSHOT_ID_COLUMN) + " FROM {METADATA_CATALOG}." +
			             SQLIdentifier(name) + filter + " ORDER BY {INLINED_ROW_ID}";
			count = CopyToBuffer(transaction, context, query, path, read_columns,
			                     InlinedFieldIds(factory, read_columns, true, true));
		}
		if (count == 0) {
			continue;
		}
		DLFile file;
		file.id = INLINED_FILE_ID;
		file.path = path;
		file.record_count = count;
		file.inlined = true;
		file.inlined_table = name;
		file.inlined_row_ids = true;
		file.has_row_id_start = false;
		result.push_back(std::move(file));
	}
	return result;
}

idx_t DeleteInlinedRows(DuckLakeTransaction &transaction, Context &context, DLTableState &table, const DLFile &file,
                        const std::vector<int64_t> &positions) {
	std::set<int64_t> unique_positions(positions.begin(), positions.end());
	auto position_list = IdList(unique_positions);
	if (!file.inlined_table.empty()) {
		auto rows = transaction.Query(context, "SELECT " + SQLIdentifier(ROW_ID_COLUMN) + " FROM read_parquet(" +
		                                           SQLString(file.path) +
		                                           ", file_row_number = true) WHERE file_row_number IN (" +
		                                           position_list + ")");
		std::lock_guard<std::mutex> guard(transaction.lock);
		auto &deleted = table.inlined_deletes[file.inlined_table];
		for (auto &row : rows) {
			deleted.insert(GetInt(row[0]));
		}
		table.inlined_delete_version++;
		return rows.size();
	}
	auto &factory = context.GetFactory();
	auto path = NewInlinedPath(transaction, INLINED_LOCAL_NAME);
	auto count = CopyToBuffer(transaction, context,
	                          "SELECT " + BufferProjection(file, table.columns, file.inlined_row_ids) +
	                              " FROM read_parquet(" + SQLString(file.path) +
	                              ", file_row_number = true) WHERE file_row_number NOT IN (" + position_list +
	                              ") ORDER BY file_row_number",
	                          path, table.columns, InlinedFieldIds(factory, table.columns, file.inlined_row_ids, false));
	std::lock_guard<std::mutex> guard(transaction.lock);
	for (auto it = table.new_files.begin(); it != table.new_files.end(); ++it) {
		if (it->path == file.path) {
			if (count == 0) {
				table.new_files.erase(it);
			} else {
				it->path = path;
				it->record_count = count;
				it->inlined_columns = table.columns;
			}
			break;
		}
	}
	return static_cast<idx_t>(file.record_count - count);
}

std::string CreateInlinedTableSQL(const DLTableState &table, const std::string &schema_version) {
	auto name = "ducklake_inlined_data_" + std::to_string(table.id) + "_" + schema_version;
	std::string sql = "CREATE TABLE IF NOT EXISTS {METADATA_CATALOG}." + SQLIdentifier(name) +
	                  "({INLINED_ROW_ID} BIGINT, {INLINED_BEGIN} BIGINT, {INLINED_END} BIGINT";
	for (auto &column : table.columns) {
		sql += ", " + SQLIdentifier(column.name) + " " + column.DuckDBType();
	}
	sql += ");\nINSERT INTO {METADATA_CATALOG}.ducklake_inlined_data_tables VALUES (" + std::to_string(table.id) +
	       ", " + SQLString(name) + ", " + schema_version + ");\n";
	return sql;
}

} // namespace ducklake_v2
