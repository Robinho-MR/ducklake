//===----------------------------------------------------------------------===//
//                         DuckLake
//
// ducklake_v2.hpp
//
// DuckLake on DuckDB's stable C++ API (tools/cpp/duckdb_cpp.hpp): a virtual
// catalog over the DuckLake metadata tables, read and written through SQL on
// a connection of the database DuckLake runs in.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb_cpp_extension.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ducklake_v2 {

using namespace duckdb::cxx;

//! The name of the database type, as ATTACH 'ducklake:...' and ATTACH ... (TYPE
//! ducklake) resolve it
constexpr const char *DUCKLAKE_TYPE = "ducklake";
//! The DuckLake format version a new DuckLake gets; 1.0 is still read and written
constexpr const char *DUCKLAKE_VERSION = "1.1";
constexpr const char *DUCKLAKE_VERSION_1_0 = "1.0";

//===--------------------------------------------------------------------===//
// Utilities
//===--------------------------------------------------------------------===//
std::string SQLString(const std::string &text);
std::string SQLIdentifier(const std::string &text);
std::string Lower(std::string text);
std::string GenerateUUID();
//! The DuckLake name of a type, e.g. int32 for INTEGER, or struct for a STRUCT
std::string ToDuckLakeType(const LogicalType &type);
//! The DuckDB name of the DuckLake type of a leaf column, e.g. INTEGER for
//! int32
std::string FromDuckLakeType(const std::string &type);

//! The text with every occurrence of `from` replaced by `to`
std::string ReplaceText(std::string text, const std::string &from, const std::string &to);
//! Whether the metadata of a DuckLake version migrates to this version
bool IsMigratableVersion(const std::string &version);
//! Runs every statement of a SQL string
void ExecuteAll(Connection &conn, const std::string &sql);
//! Reads every row of a query result as values
std::vector<std::vector<Value>> FetchAll(QueryResult result);
int64_t GetInt(const Value &value, int64_t null_value = -1);
std::string GetText(const Value &value);

//===--------------------------------------------------------------------===//
// Metadata
//===--------------------------------------------------------------------===//
//! A column of a table, with its DuckLake field id and its nested fields
struct DLColumn {
	int64_t id = 0;
	std::string name;
	//! The DuckLake type of the column itself: e.g. int32, or struct, list or map
	//! for a nested column
	std::string type;
	bool nulls_allowed = true;
	//! The value text of a literal default, or the SQL of an expression default
	std::optional<std::string> default_value;
	//! "literal" or "expression"
	std::string default_value_type = "literal";
	//! The value text of the default of the rows that predate the column
	std::optional<std::string> initial_default;
	std::optional<std::string> comment;
	//! Whether the transaction set the comment
	bool comment_changed = false;
	std::vector<DLColumn> children;

	//! The DuckDB type of the column, as SQL
	std::string DuckDBType() const;
	//! The default as the SQL of an expression
	std::optional<std::string> DefaultSQL(Factory &factory) const;
};

//! Whether a top-level column has the name, case-insensitively
bool HasColumnNamed(const std::vector<DLColumn> &columns, const std::string &name);

//! The field ids a skip_stats_columns value names, with their nested fields; unusable entries are ignored
std::set<int64_t> SkippedStatsFields(const std::string &option, const std::vector<DLColumn> &columns);
//! The key=value directories of a path, the first of a key winning
std::map<std::string, std::string> ParseHivePartitions(const std::string &path);
//! The value of a hive partition directory, unescaped; nothing for NULL
std::optional<std::string> HivePartitionValue(const std::string &text, bool is_varchar);
//! The first component of a name map path for a column read from a hive partition of the file path: the second
//! component is the key
constexpr const char *HIVE_NAME_MAP_MARKER = "\x01hive";
//! Drops the bounds of the skipped fields from file statistics, keeping their counts
void StripSkippedStats(std::map<int64_t, std::map<std::string, std::string>> &stats, const std::set<int64_t> &skipped);

//! Builds a column of a new table from its DuckDB type, numbering it and its
//! nested fields from next_id
DLColumn MakeColumn(const std::string &name, const LogicalType &type, int64_t &next_id);

//! A partition key of a table: a transform of a top-level column, e.g.
//! identity, year or bucket(4)
struct DLPartitionField {
	int64_t column_id = 0;
	std::string transform;

	bool operator==(const DLPartitionField &other) const {
		return column_id == other.column_id && transform == other.transform;
	}
};

//! A sort key of a table, as ducklake_sort_expression stores it
struct DLSortField {
	std::string expression;
	//! ASC or DESC
	std::string direction = "ASC";
	//! NULLS_FIRST or NULLS_LAST
	std::string null_order = "NULLS_LAST";

	bool operator==(const DLSortField &other) const {
		return expression == other.expression && direction == other.direction && null_order == other.null_order;
	}
};

//! A file partition id that stands for the first spec the transaction set,
//! whose id the commit assigns; the n-th spec it set is PENDING_PARTITION_ID -
//! n
constexpr int64_t PENDING_PARTITION_ID = -2;

//! A data file of a table
struct DLFile {
	//! The id in the metadata; -1 for a file the transaction wrote
	int64_t id = -1;
	std::string path;
	int64_t record_count = 0;
	int64_t file_size = 0;
	int64_t footer_size = 0;
	int64_t row_id_start = 0;
	//! False for a file whose metadata has no row_id_start
	bool has_row_id_start = true;
	//! The snapshot that added the file; -1 for a file the transaction wrote
	int64_t begin_snapshot = -1;
	//! For a compacted file holding the rows of several snapshots: the newest
	//! of them, while its rows record their own
	int64_t partial_max = -1;
	//! The delete file of the file, if any
	int64_t delete_file_id = -1;
	std::string delete_path;
	int64_t delete_count = 0;
	//! The statistics of the leaf columns: by column id, then by name, e.g. min,
	//! max, null_count, contains_nan
	std::map<int64_t, std::map<std::string, std::string>> column_statistics;
	//! The number of row groups of a parquet file the transaction wrote; -1 when unknown
	int64_t row_group_count = -1;
	//! A file ducklake_add_data_files adds: it is not the transaction's to remove
	bool external = false;
	//! The partition spec the file was written with; -1 for none
	int64_t partition_id = -1;
	//! The value of each partition key, by key index; nothing for NULL
	std::vector<std::optional<std::string>> partition_values;
	//! For a file added by ducklake_add_data_files: the column id each of its columns is read as, by path, parents
	//! first; and the id of the mapping in the metadata
	std::vector<std::pair<std::vector<std::string>, int64_t>> name_map;
	int64_t mapping_id = -1;
	//! Whether the rows are inlined in the metadata, read from a buffer of the inlined file system
	bool inlined = false;
	//! For committed inlined rows: the metadata table holding them; empty for rows the transaction inlined
	std::string inlined_table;
	//! Whether the buffer holds the row id of each row, as the rows an update rewrites do
	bool inlined_row_ids = false;
	//! For rows the transaction inlined: the columns of the buffer, which an ALTER of the transaction may change
	std::vector<DLColumn> inlined_columns;
};

//! A delete file the transaction wrote, holding every row deleted from a data
//! file
struct DLNewDelete {
	//! Empty when every row of a committed file is deleted: the commit then ends
	//! the file, as the original does
	std::string path;
	int64_t delete_count = 0;
	int64_t file_size = 0;
	int64_t footer_size = 0;
	//! -1 when unknown
	int64_t row_group_count = -1;
};

struct DLSchemaState {
	//! -1 for a schema created in the transaction, until it commits
	int64_t id = -1;
	std::string name;
	//! The absolute path of the schema's directory, ending in /
	std::string path;
	bool created = false;
	bool dropped = false;
};

struct DLTableState {
	//! -1 for a table created in the transaction, until it commits
	int64_t id = -1;
	std::string uuid;
	std::shared_ptr<DLSchemaState> schema;
	std::string name;
	std::vector<DLColumn> columns;
	//! The absolute path of the table's directory, ending in /
	std::string path;
	//! The path as stored, relative to the schema's path
	std::string stored_path;
	int64_t next_column_id = 1;
	//! The snapshot the state was read at
	int64_t snapshot = -1;
	bool files_loaded = false;
	std::vector<DLFile> files;

	std::optional<std::string> comment;
	bool comment_changed = false;

	//! The partition keys; empty when the table is not partitioned
	std::vector<DLPartitionField> partition;
	//! The id of the partition spec in the metadata; -1 for none or a new one
	int64_t partition_id = -1;
	bool partition_changed = false;
	//! The specs the transaction set, in order: the last is `partition`
	std::vector<std::vector<DLPartitionField>> partition_specs;
	//! The spec and its id before the transaction changed it
	std::vector<DLPartitionField> committed_partition;
	int64_t committed_partition_id = -1;
	//! The ids the commit gave partition_specs
	std::vector<int64_t> partition_spec_ids;
	std::vector<DLSortField> sort;
	int64_t sort_id = -1;
	bool sort_changed = false;
	std::vector<DLSortField> committed_sort;
	//! The name and columns before the transaction altered the table
	bool committed_saved = false;
	std::string committed_name;
	std::vector<DLColumn> committed_columns;

	//! The partition id files written now get
	int64_t WritePartitionId() const {
		if (!partition_changed) {
			return partition_id;
		}
		return PENDING_PARTITION_ID - static_cast<int64_t>(partition_specs.size()) + 1;
	}
	//! Sets the partitioning, keeping the spec and id the transaction began with
	void SetPartition(std::vector<DLPartitionField> new_partition) {
		if (!partition_changed) {
			committed_partition = partition;
			committed_partition_id = partition_id;
			partition_changed = true;
		}
		partition = std::move(new_partition);
		partition_specs.push_back(partition);
	}
	void SetSort(std::vector<DLSortField> new_sort) {
		if (!sort_changed) {
			committed_sort = sort;
			sort_changed = true;
		}
		sort = std::move(new_sort);
	}
	//! The table options the transaction set (a value) or reset (nothing)
	std::map<std::string, std::optional<std::string>> pending_options;

	bool created = false;
	bool dropped = false;
	bool altered = false;
	//! Whether the transaction changed the columns or the partitioning, which
	//! gives the table a new schema version
	bool schema_version_changed = false;
	bool deleted_from = false;
	std::vector<DLFile> new_files;
	//! By the path of the data file
	std::map<std::string, DLNewDelete> new_deletes;
	//! Files the transaction wrote and no longer needs, removed once it ends: a statement may still read them
	std::vector<std::string> obsolete_files;
	//! The inlined data tables of the table, by schema version
	std::map<int64_t, std::string> inlined_tables;
	//! The row ids the transaction deleted from committed inlined rows, by inlined data table
	std::map<std::string, std::set<int64_t>> inlined_deletes;
	//! Counts the changes to inlined_deletes, which name the buffers of the committed inlined rows
	int64_t inlined_delete_version = 0;
};

struct DLViewState {
	int64_t id = -1;
	std::string uuid;
	std::shared_ptr<DLSchemaState> schema;
	std::string name;
	std::string sql;
	std::vector<std::string> aliases;
	std::optional<std::string> comment;
	//! The comments of the columns, by the names the query of the view gives them
	std::map<std::string, std::optional<std::string>> column_comments;
	//! Whether the transaction set a comment of the view or of one of its columns
	bool comment_changed = false;
	//! Whether it set the comment of the view itself
	bool view_comment_changed = false;
	std::set<std::string> changed_column_comments;
	//! The name the view was committed under, once the transaction renames it
	std::optional<std::string> committed_name;
	bool created = false;
	bool dropped = false;

	bool Renamed() const {
		return committed_name && *committed_name != name;
	}
};

//! A parameter of a macro implementation, as ducklake_macro_parameters stores
//! it
struct DLMacroParameter {
	std::string name;
	//! The DuckLake type, or unknown for a parameter without one
	std::string type = "unknown";
	//! The default as text: a literal value or the SQL of an expression; NULL
	//! when there is none
	std::string default_value = "NULL";
	//! The DuckLake type of a literal default, expression, null, or unknown when
	//! there is none
	std::string default_value_type = "unknown";
};

//! An overload of a macro, as ducklake_macro_impl stores it
struct DLMacroImpl {
	std::string sql;
	//! scalar or table
	std::string type;
	std::vector<DLMacroParameter> parameters;
};

struct DLMacroState {
	int64_t id = -1;
	std::shared_ptr<DLSchemaState> schema;
	std::string name;
	std::vector<DLMacroImpl> impls;
	bool created = false;
	bool dropped = false;

	bool IsTableMacro() const {
		return !impls.empty() && impls[0].type == "table";
	}
	//! The macro as a CREATE MACRO statement
	std::string ToSQL() const;
};

//! The schemas, tables and views of a DuckLake at a snapshot, as a transaction
//! sees them
struct DLCatalogState {
	int64_t snapshot = -1;
	std::vector<std::shared_ptr<DLSchemaState>> schemas;
	std::vector<std::shared_ptr<DLTableState>> tables;
	std::vector<std::shared_ptr<DLViewState>> views;
	std::vector<std::shared_ptr<DLMacroState>> macros;

	std::shared_ptr<DLMacroState> FindMacro(const DLSchemaState &schema, const std::string &name, bool table) const;
	std::shared_ptr<DLSchemaState> FindSchema(const std::string &name) const;
	std::shared_ptr<DLTableState> FindTable(const DLSchemaState &schema, const std::string &name) const;
	std::shared_ptr<DLViewState> FindView(const DLSchemaState &schema, const std::string &name) const;
};

//! Throws, as the original does, when a table function names a view instead of a table
void CheckNotView(const DLCatalogState &catalog, const DLSchemaState *schema, const std::string &name);

struct DLSnapshot {
	int64_t id = -1;
	int64_t schema_version = 0;
	int64_t next_catalog_id = 0;
	int64_t next_file_id = 0;
};

//===--------------------------------------------------------------------===//
// Catalog entries
//===--------------------------------------------------------------------===//
class DuckLakeDatabase;
class DuckLakeSchema;
//! The log type each metadata query is logged under
constexpr const char *METADATA_LOG_TYPE = "DuckLakeMetadata";

class DuckLakeTransaction;

class DuckLakeTable final : public VirtualTableEntry {
public:
	DuckLakeTable(DuckLakeSchema &schema, const VirtualTableInfo &info, std::shared_ptr<DLTableState> state);

	void BindScan(ScanBindInput &input) override;
	//! The record count of the table stats at the snapshot, as the original reports it
	std::optional<idx_t> GetCardinality(CardinalityInput &input) override;
	void PlanModification(ModifyPlanInput &input) override;
	std::unique_ptr<VirtualTableModification> BeginModification(ModifyBeginInput &input) override;

	std::shared_ptr<DLTableState> state;
};

class DuckLakeSchema final : public VirtualSchemaEntry {
public:
	DuckLakeSchema(DuckLakeDatabase &database, std::shared_ptr<DLSchemaState> state, int64_t snapshot);

	VirtualCatalogEntry *FindTable(TableFindInput &input) override;
	void ListTables(TableListInput &input) override;
	VirtualTableEntry &CreateTable(TableCreateInput &input) override;
	VirtualViewEntry &CreateView(ViewCreateInput &input) override;
	void DropTable(VirtualTableEntry &table, TableDropInput &input) override;
	void DropView(VirtualViewEntry &view, ViewDropInput &input) override;
	void PlanCreateTableAs(ModifyPlanInput &input) override;
	void AlterTable(VirtualTableEntry &table, TableAlterInput &input) override;
	void AlterView(VirtualViewEntry &view, TableAlterInput &input) override;
	void SetComment(VirtualCatalogEntry &entry, CommentInput &input) override;
	VirtualFunctionEntry *FindFunction(FunctionFindInput &input) override;
	void ListFunctions(FunctionListInput &input) override;
	VirtualFunctionEntry &CreateMacro(MacroCreateInput &input) override;
	void DropFunction(VirtualFunctionEntry &function, FunctionDropInput &input) override;

	DuckLakeDatabase &GetDuckLakeDatabase();
	//! The entry of a table or view state, built once per transaction (and again
	//! after an ALTER)
	VirtualTableEntry &GetTableEntry(Context &context, const std::shared_ptr<DLTableState> &table);
	VirtualViewEntry &GetViewEntry(const std::shared_ptr<DLViewState> &view);
	VirtualFunctionEntry &GetMacroEntry(const std::shared_ptr<DLMacroState> &macro);
	//! The table macro DuckLake defines in every schema, e.g. snapshots(), or
	//! null
	VirtualFunctionEntry *GetBuiltInMacro(const std::string &name);
	//! Builds the entry of a table again the next time, after it changed
	void Invalidate(const void *state);

	std::shared_ptr<DLSchemaState> state;
	//! The snapshot the schema was found at
	int64_t snapshot;

private:
	std::map<const void *, std::unique_ptr<VirtualCatalogEntry>> entries;
	std::vector<std::unique_ptr<VirtualCatalogEntry>> graveyard;
	std::map<std::string, std::unique_ptr<VirtualFunctionEntry>> built_in_macros;
};

//===--------------------------------------------------------------------===//
// Transactions
//===--------------------------------------------------------------------===//
class DuckLakeTransaction final : public VirtualCatalogTransaction {
public:
	DuckLakeTransaction(DuckLakeDatabase &database, bool read_only);
	~DuckLakeTransaction() override;

	void Commit(Context &context) override;
	void Rollback(Context &context) override;

	//! Runs a query on the metadata in the transaction, with {METADATA_CATALOG}
	//! replaced
	std::vector<std::vector<Value>> Query(Context &context, const std::string &sql);
	std::vector<std::vector<Value>> Query(Context &context, const std::string &sql, const std::vector<Value> &params);
	//! The snapshot the transaction reads
	const DLSnapshot &GetSnapshot(Context &context);
	//! The catalog at the transaction's snapshot, with its changes; or at another
	//! snapshot, read-only
	DLCatalogState &GetCatalog(Context &context);
	DLCatalogState &GetCatalogAt(Context &context, int64_t snapshot);
	//! The snapshot an AT clause names
	int64_t ResolveAtClause(Context &context, const AtClause &at_clause);
	//! The snapshot at a version or a time, as the original resolves AT clauses and change feed bounds: the
	//! newest at or before a time, or the oldest at or after it for a lower bound
	int64_t ResolveSnapshot(Context &context, const std::string &unit, const Value &value, bool lower_bound);
	//! The files of a table as the transaction sees them
	std::vector<DLFile> GetFiles(Context &context, DLTableState &table);
	//! The schema entry of a schema state
	DuckLakeSchema &GetSchemaEntry(const std::shared_ptr<DLSchemaState> &schema, int64_t snapshot);
	void CheckWritable(const char *operation);
	//! Removes the data and delete files the transaction wrote for a table and did not commit
	void RemoveUncommittedFiles(Context &context, DLTableState &table);
	//! Removes the files the transaction wrote and replaced
	void RemoveObsoleteFiles(Context &context, DLTableState &table);
	//! Records a file the transaction wrote or added, which an orphan cleanup keeps while the transaction is open
	void NoteWrittenFiles(const std::vector<DLFile> &files);
	void NoteWrittenFile(const std::string &path);
	//! The fields whose bounds the skip_stats_columns option of a committed table leaves out
	std::set<int64_t> GetSkippedStatsFields(Context &context, const DLTableState &table);

	DuckLakeDatabase &database;
	bool read_only;
	std::mutex lock;
	//! The directory the files of a CREATE TABLE ... AS were written to, for the
	//! table it creates
	std::string pending_create_table_as_path;
	//! The files the compaction functions of this transaction wrote
	std::set<int64_t> compacted_files;
	//! The tables whose inlined rows this transaction flushed
	std::set<int64_t> flushed_tables;
	//! Names the buffers of the inlined file system this transaction made
	std::string inlined_key;
	//! The author, message and extra info set_commit_message gave the snapshot of the commit
	bool commit_info_set = false;
	std::optional<std::string> commit_author;
	std::optional<std::string> commit_message;
	std::optional<std::string> commit_extra_info;

	//! Runs one statement on the metadata in the transaction, which reads the collection as a table named `name`
	std::vector<std::vector<Value>> QueryWithCollection(Context &context, const std::string &sql,
	                                                    const std::string &name,
	                                                    const ColumnDataCollection &collection,
	                                                    const std::vector<std::string> &column_names);

private:
	Connection &GetConnection(Context &context);
	void LoadCatalog(Context &context, DLCatalogState &state, int64_t snapshot);
	void LoadFiles(Context &context, DLTableState &table);
	//! The name maps of ducklake_name_mapping, by mapping id
	std::map<int64_t, std::vector<std::pair<std::vector<std::string>, int64_t>>>
	LoadNameMaps(Context &context, const std::set<int64_t> &mapping_ids);
	bool HasChanges() const;
	void RemoveAllUncommittedFiles(Context &context);
	//! Whether the transaction only appends files to tables, so it can retry on a
	//! newer snapshot
	bool IsAppendOnly() const;
	//! Throws, as the original does, when a transaction that committed after
	//! `base_snapshot` conflicts with this one; otherwise this one can commit on
	//! top of it
	void CheckForConflicts(Context &context, int64_t base_snapshot);
	void WriteCommit(Context &context);

private:
	std::optional<Connection> conn;
	bool snapshot_loaded = false;
	DLSnapshot snapshot;
	std::unique_ptr<DLCatalogState> catalog;
	std::map<int64_t, std::unique_ptr<DLCatalogState>> catalogs_at;
	std::map<const DLSchemaState *, std::unique_ptr<DuckLakeSchema>> schema_entries;
	std::vector<std::unique_ptr<DuckLakeSchema>> graveyard;
};

//===--------------------------------------------------------------------===//
// The database
//===--------------------------------------------------------------------===//
class DuckLakeDatabase final : public VirtualDatabase {
public:
	explicit DuckLakeDatabase(VirtualCatalog::AttachInput &input);

	std::unique_ptr<VirtualCatalogTransaction> BeginTransaction(BeginTransactionInput &input) override;
	VirtualSchemaEntry *FindSchema(SchemaFindInput &input) override;
	void ListSchemas(SchemaListInput &input) override;
	VirtualSchemaEntry &CreateSchema(SchemaCreateInput &input) override;
	void DropSchema(VirtualSchemaEntry &schema, SchemaDropInput &input) override;
	void OnDetach(Context &context) override;
	void Checkpoint(Context &context, bool force) override;

	//! The query with {METADATA_CATALOG} replaced by the metadata catalog (and
	//! schema)
	std::string Format(const std::string &sql) const;
	//! The newest snapshot committed through this attachment, if any
	std::optional<int64_t> GetLastCommit();
	void SetLastCommit(int64_t snapshot_id);

	std::mutex last_commit_lock;
	std::optional<int64_t> last_commit;
	//! The open transactions, and the files each wrote or added
	std::mutex transactions_lock;
	std::map<const DuckLakeTransaction *, std::set<std::string>> written_files;
	//! The files open transactions wrote or added
	std::vector<std::string> GetWrittenFiles();
	//! The record counts of the tables at a snapshot, read once per snapshot for all tables
	std::map<int64_t, int64_t> GetRecordCounts(DuckLakeTransaction &transaction, Context &context);
	std::mutex record_counts_lock;
	int64_t record_counts_snapshot = -1;
	std::map<int64_t, int64_t> record_counts;
	//! The DuckLake attached under a name
	static DuckLakeDatabase &Find(Context &context, const std::string &name);

	std::string name;
	std::string metadata_catalog;
	std::string metadata_schema;
	std::string data_path;
	//! The DuckLake format version of the catalog: "1.0" or "1.1"
	std::string version = DUCKLAKE_VERSION;
	bool read_only = false;

	bool SupportsV1_1() const {
		return version != DUCKLAKE_VERSION_1_0;
	}
	//! The metadata columns of inlined data tables, prefixed from 1.1 on
	std::string InlinedRowId() const {
		return SupportsV1_1() ? "_ducklake_row_id" : "row_id";
	}
	std::string InlinedBegin() const {
		return SupportsV1_1() ? "_ducklake_begin_snapshot" : "begin_snapshot";
	}
	std::string InlinedEnd() const {
		return SupportsV1_1() ? "_ducklake_end_snapshot" : "end_snapshot";
	}
	//! Whether the attach attached the metadata database, which a detach then
	//! detaches
	bool owns_metadata_catalog = false;
	//! The snapshot a read-only attach is pinned to, as an AT clause would name
	//! it
	std::optional<std::string> pinned_version;
	std::optional<std::string> pinned_time;
	//! The DATA_INLINING_ROW_LIMIT of the attach, if given
	std::optional<std::string> attach_inlining_limit;
	VirtualScanFunction scan_function;

private:
	void Initialize(Connection &conn, VirtualCatalog::AttachInput &input);
	//! Migrates the metadata of an older DuckLake version to this one
	void MigrateToCurrentVersion(Connection &conn, std::string version);
	//! Migrates a 1.0 (or 1.1-dev1) catalog to 1.1
	void MigrateV10(Connection &conn, bool from_dev1);
	void MigrateInlinedColumnNames(Connection &conn);
};

//===--------------------------------------------------------------------===//
// Scans and writes
//===--------------------------------------------------------------------===//
//! The columns a rewritten file may hold next to the table's: the snapshot
//! and the row id of each row, by their reserved field ids
constexpr int64_t SNAPSHOT_ID_FIELD_ID = 2147483539;
constexpr int64_t ROW_ID_FIELD_ID = 2147483540;
//! The row id of the first row the transaction inserts into a table, until the commit assigns the real ones
constexpr int64_t TRANSACTION_LOCAL_ROW_ID_START = 1000000000000000000;
constexpr const char *SNAPSHOT_ID_COLUMN = "_ducklake_internal_snapshot_id";
constexpr const char *ROW_ID_COLUMN = "_ducklake_internal_row_id";

//===--------------------------------------------------------------------===//
// Writes
//===--------------------------------------------------------------------===//
TableFunction MakeScanFunction(Factory &factory);
//! The `schema` option of the reader: the columns of a table by field id
Value MakeReaderSchema(Factory &factory, const std::vector<DLColumn> &columns);
//! Declares that an insert writes parquet files with the field ids of the
//! columns to a directory
struct DLWriteLayout;
void PlanParquetWrite(ModifyPlanInput &input, Context &context, DuckLakeTransaction &transaction,
                      const std::string &directory, const std::vector<DLColumn> &columns, int64_t schema_id,
                      int64_t table_id, const DLWriteLayout &layout);
//! The value of a DuckLake option for a table, its schema or globally, in
//! that order, as the transaction sees it
std::optional<std::string> GetTableOption(DuckLakeTransaction &transaction, Context &context, const std::string &key,
                                          int64_t schema_id, int64_t table_id,
                                          const std::map<std::string, std::optional<std::string>> *pending = nullptr);
//! The statistics of the columns of a write, by column id, from those the
//! writer reports by quoted column path
std::map<int64_t, std::map<std::string, std::string>>
StatisticsByColumnId(const std::vector<DLColumn> &columns,
                     const std::map<std::string, std::map<std::string, std::string>> &statistics);
//! The name prefix, followed by the column id, a write gives a column whose
//! name a partition key takes
std::string RenamedColumnPrefix();
//! The quoted paths of the leaf columns, e.g. "s"."a", by column id
std::map<int64_t, std::string> LeafColumnPaths(const std::vector<DLColumn> &columns);
//! Creates a directory and its parents
void CreateDirectories(Context &context, const std::string &path);
//! Removes a file the transaction wrote, if it exists; an inlined buffer is left alone
void RemoveWrittenFile(Context &context, const std::string &path);

//! The field id of a column, as the FIELD_IDS option of a parquet write
//! takes it
Value MakeFieldId(Factory &factory, const DLColumn &column);

//===--------------------------------------------------------------------===//
// Partitioning, sorting and table options
//===--------------------------------------------------------------------===//
//! The partition keys of PARTITIONED BY, as SQL, against the columns of a table
//! Fails for a type the DuckLake version cannot store, e.g. NULL before 1.1
void CheckTypeForVersion(const std::string &version, const LogicalType &type);
std::vector<DLPartitionField> ParsePartitionKeys(const std::vector<std::string> &keys,
                                                 const std::vector<DLColumn> &columns, const std::string &version);
//! The sort keys of SORTED BY, as SQL (an ORDER BY list entry each)
std::vector<DLSortField> ParseSortKeys(const std::vector<std::string> &keys, const std::vector<DLColumn> &columns);
//! The sort expression with its references to a renamed column renamed, as the
//! original rewrites them
std::string RenameColumnReferences(const std::string &expression, const std::string &old_name,
                                   const std::string &new_name);
//! The names the partition keys have in the hive paths and partition values
std::vector<std::string> PartitionKeyNames(const std::vector<DLPartitionField> &partition,
                                           const std::vector<DLColumn> &columns);
//! The ORDER BY list of the sort keys
std::string SortOrderBy(const std::vector<DLSortField> &sort);
//! Throws if a column cannot be dropped because the table is partitioned or
//! sorted by it
void CheckDropColumn(const DLTableState &table, const DLColumn &column);
//! The table options of WITH (...) or SET (...), checked and as stored
std::map<std::string, std::string> ParseTableOptions(Connection &conn,
                                                     const std::vector<std::pair<std::string, Value>> &options);
//! Checks the names of the table options of RESET (...)
void CheckResetOptions(const std::vector<std::string> &options);
//! The SQL of the value a partition key has for a row, over its column
std::string PartitionKeyExpression(const DLPartitionField &field, const DLColumn &column);
//! Whether a name is a DuckLake option, as set_option and table options take
bool IsDuckLakeOption(const std::string &option);
//! The layout the writes to a table use
DLWriteLayout GetWriteLayout(const DLTableState &table);
//! Registers murmur3_32, the hash of the bucket partition transform
void RegisterMurmur3(Extension &extension, Factory &factory);
//! The partition value a bucket key of the column has for a value, as the writer computes it; nothing when the value
//! does not cast to the column, is NULL or NaN, or equal values can hash to other buckets
std::optional<std::string> BucketPartitionValue(Factory &factory, const DLColumn &column, idx_t bucket_count,
                                                const Value &value);
//! The layout of a write: how the files are partitioned and sorted
struct DLWriteLayout {
	std::vector<DLPartitionField> partition;
	int64_t partition_id = -1;
	std::vector<DLSortField> sort;
	//! The table options the transaction set or reset, which take the place of
	//! the stored ones
	const std::map<std::string, std::optional<std::string>> *pending_options = nullptr;
};

//===--------------------------------------------------------------------===//
// Data inlining
//===--------------------------------------------------------------------===//
//! The prefix of the buffers the inlined rows are read from, as parquet files
constexpr const char *INLINED_PREFIX = "ducklake-inlined://";
//! The name the rows a transaction inlines have, as in the original
constexpr const char *INLINED_LOCAL_NAME = "__ducklake_inlined_transaction_local_data";
//! The id a file of committed inlined rows has
constexpr int64_t INLINED_FILE_ID = -3;
void RegisterInlinedFileSystem(Extension &extension);
bool IsInlinedPath(const std::string &path);
//! Whether bounds of a column of the DuckLake type read back the same on any connection
bool IsBoundedType(const std::string &type);
//! A bound of a column across the statistics of files, as ducklake_table_column_stats keeps it
struct ColumnBound {
	enum class State { NO_VALUES, BOUNDED, UNKNOWN };
	State state = State::NO_VALUES;
	std::vector<std::string> mins;
	std::vector<std::string> maxes;
	//! Whether each bound is attained, rather than truncated
	std::vector<bool> min_exact;
	std::vector<bool> max_exact;
	bool null_known = true;
	int64_t null_count = 0;
	int64_t count = 0;
	//! Whether every file tells whether it holds NaN, and whether one does; the bounds leave NaN out
	bool nan_known = true;
	bool has_nan = false;

	//! Adds the statistics of a file of the given number of rows, by statistic name; none when null
	void AddFile(const std::map<std::string, std::string> *stats, int64_t record_count);
	//! The SQL of a list function (list_min, list_max) over the values as the type; NULL when one does not cast
	static std::string BoundSQL(const char *function, const std::vector<std::string> &values,
	                            const std::string &type);
	//! The SQL of whether the files that attain a bound all attain it exactly
	static std::string ExactSQL(const std::string &bound, const std::vector<std::string> &values,
	                            const std::vector<bool> &exact, const std::string &type);
};
//! The column statistics of the rows of an inlined buffer, by column id; empty when unknown
std::map<int64_t, std::map<std::string, std::string>> InlinedBufferStatistics(const std::string &path);
//! A new path of the inlined file system, named `name`, for a buffer of the transaction
std::string NewInlinedPath(DuckLakeTransaction &transaction, const std::string &name);
//! Drops the buffers of a transaction
void RemoveInlinedBuffers(const std::string &key);
std::string InlinedTableName(int64_t table_id, int64_t schema_version);
//! Why the rows of a table with these columns cannot be inlined; empty when they can
std::string InliningObstacle(const std::vector<DLColumn> &columns, bool prefixed);
//! Fails for a column name the metadata columns of inlined data tables reserve
void CheckReservedColumnName(DuckLakeTransaction &transaction, Context &context, const std::string &name,
                             int64_t schema_id, int64_t table_id);
//! The number of rows up to which an insert into a table is inlined; 0 when it is written to files, with a warning
//! logged when the columns are the reason
idx_t GetInliningLimit(DuckLakeTransaction &transaction, Context &context, const std::string &table_name,
                       const std::vector<DLColumn> &columns, int64_t schema_id, int64_t table_id,
                       const std::map<std::string, std::optional<std::string>> *pending, bool log_obstacle);
//! The FIELD_IDS option of a buffer of inlined rows, as SQL
std::string InlinedFieldIds(Factory &factory, const std::vector<DLColumn> &columns, bool row_ids, bool snapshots);
//! Writes rows a statement inlines to a new buffer of the transaction, appended to the rows the transaction
//! inlined into the table before
void AddInlinedRows(DuckLakeTransaction &transaction, Context &context, DLTableState &table, const std::string &select,
                    bool row_ids, const ColumnDataCollection *collection);
//! The columns of an inlined data table of a schema version, as the table's columns of the same ids: a SELECT list
//! ending in ", ", and the columns it reads
std::string InlinedProjection(const std::function<std::vector<std::vector<Value>>(const std::string &)> &query,
                              const DLTableState &table, int64_t schema_version, std::vector<DLColumn> &read_columns);
//! The SELECT list reading the buffer of rows the transaction inlined as the columns, matched by column id, and
//! with the row id column when asked for
std::string BufferProjection(const DLFile &file, const std::vector<DLColumn> &columns, bool row_ids);
//! Materializes the committed inlined rows of a table, as the transaction sees them, and returns their files
std::vector<DLFile> GetCommittedInlinedFiles(DuckLakeTransaction &transaction, Context &context, DLTableState &table);
//! Deletes rows by position from a buffer of inlined rows
idx_t DeleteInlinedRows(DuckLakeTransaction &transaction, Context &context, DLTableState &table, const DLFile &file,
                        const std::vector<int64_t> &positions);
//! Stands for the schema version of a commit in its SQL, until it is known
constexpr const char *INLINED_SCHEMA_VERSION = "{INLINED_SCHEMA_VERSION}";
//! The SQL that creates the inlined data table of a table at a schema version, and registers it
std::string CreateInlinedTableSQL(const DLTableState &table, const std::string &schema_version);

//===--------------------------------------------------------------------===//
// Functions
//===--------------------------------------------------------------------===//
//! The absolute path of a file of a metadata row aliased `file`, resolved
//! through the paths of the schema `s` and table `t` it belongs to
std::string FilePathSQL(const std::string &data_path, const std::string &file);
std::string CatalogArgument(TableFunction::BindReplaceInput &input);
//! A named argument; nothing when omitted, or when NULL and `allow_null`, which otherwise fails
std::optional<std::string> NamedArgument(TableFunction::BindReplaceInput &input, const std::string &name,
                                         bool allow_null = false);
//! The default text of a VARCHAR named parameter without one
constexpr const char *UNSET_ARGUMENT = "\x01ducklake_unset";
//! Whether a named argument holds the default of a parameter without one, i.e. the call omitted it
bool IsUnsetArgument(const Value &value);
//! Throws, as the original does, when a named argument is an explicit NULL
void CheckNamedNotNull(const std::string &name, const Value &value);
//! The rows of ducklake_snapshots() for the snapshots of a relation
std::string SnapshotsSQL(const std::string &snapshots);
//! Registers a function that is replaced by a query when it is bound. Named
//! parameters are "name" (VARCHAR) or "name TYPE".
void RegisterBindReplace(Extension &extension, Factory &factory, const std::string &name,
                         TableFunction::BindReplaceCallback callback, idx_t positional,
                         const std::vector<std::string> &named = {}, const std::vector<std::string> &types = {});
void RegisterMaintenanceFunctions(Extension &extension, Factory &factory);
//! Checks the value of a DuckLake option, and returns it as stored
std::string NormalizeOption(Connection &conn, const std::string &option, const Value &value);
//! Parses a size such as 512MB or 10KiB into bytes
int64_t ParseSize(const std::string &text);
void RegisterFunctions(Extension &extension, Factory &factory);

} // namespace ducklake_v2
