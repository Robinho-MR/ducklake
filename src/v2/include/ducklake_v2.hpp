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
//! The DuckLake format version this implementation reads and writes
constexpr const char *DUCKLAKE_VERSION = "1.0";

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
	std::optional<std::string> default_value;
	std::optional<std::string> initial_default;
	std::optional<std::string> comment;
	//! Whether the transaction set the comment
	bool comment_changed = false;
	std::vector<DLColumn> children;

	//! The DuckDB type of the column, as SQL
	std::string DuckDBType() const;
};

//! Whether a top-level column has the name, case-insensitively
bool HasColumnNamed(const std::vector<DLColumn> &columns, const std::string &name);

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
	//! The partition spec the file was written with; -1 for none
	int64_t partition_id = -1;
	//! The value of each partition key, by key index; nothing for NULL
	std::vector<std::optional<std::string>> partition_values;
	//! For a file added by ducklake_add_data_files: the column id each of its columns is read as, by path, parents
	//! first; and the id of the mapping in the metadata
	std::vector<std::pair<std::vector<std::string>, int64_t>> name_map;
	int64_t mapping_id = -1;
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
};

struct DLViewState {
	int64_t id = -1;
	std::string uuid;
	std::shared_ptr<DLSchemaState> schema;
	std::string name;
	std::string sql;
	std::vector<std::string> aliases;
	std::optional<std::string> comment;
	bool comment_changed = false;
	bool created = false;
	bool dropped = false;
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
class DuckLakeTransaction;

class DuckLakeTable final : public VirtualTableEntry {
public:
	DuckLakeTable(DuckLakeSchema &schema, const VirtualTableInfo &info, std::shared_ptr<DLTableState> state);

	void BindScan(ScanBindInput &input) override;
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
	//! The files of a table as the transaction sees them
	std::vector<DLFile> GetFiles(Context &context, DLTableState &table);
	//! The schema entry of a schema state
	DuckLakeSchema &GetSchemaEntry(const std::shared_ptr<DLSchemaState> &schema, int64_t snapshot);
	void CheckWritable(const char *operation);

	DuckLakeDatabase &database;
	bool read_only;
	std::mutex lock;
	//! The directory the files of a CREATE TABLE ... AS were written to, for the
	//! table it creates
	std::string pending_create_table_as_path;
	//! The files the compaction functions of this transaction wrote
	std::set<int64_t> compacted_files;

private:
	Connection &GetConnection(Context &context);
	void LoadCatalog(Context &context, DLCatalogState &state, int64_t snapshot);
	void LoadFiles(Context &context, DLTableState &table);
	//! The name maps of ducklake_name_mapping, by mapping id
	std::map<int64_t, std::vector<std::pair<std::vector<std::string>, int64_t>>>
	LoadNameMaps(Context &context, const std::set<int64_t> &mapping_ids);
	bool HasChanges() const;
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

	//! The query with {METADATA_CATALOG} replaced by the metadata catalog (and
	//! schema)
	std::string Format(const std::string &sql) const;
	//! The newest snapshot committed through this attachment, if any
	std::optional<int64_t> GetLastCommit();
	void SetLastCommit(int64_t snapshot_id);

	std::mutex last_commit_lock;
	std::optional<int64_t> last_commit;
	//! The DuckLake attached under a name
	static DuckLakeDatabase &Find(Context &context, const std::string &name);

	std::string name;
	std::string metadata_catalog;
	std::string metadata_schema;
	std::string data_path;
	bool read_only = false;
	//! Whether the attach attached the metadata database, which a detach then
	//! detaches
	bool owns_metadata_catalog = false;
	//! The snapshot a read-only attach is pinned to, as an AT clause would name
	//! it
	std::optional<std::string> pinned_version;
	std::optional<std::string> pinned_time;
	VirtualScanFunction scan_function;

private:
	void Initialize(Connection &conn, VirtualCatalog::AttachInput &input);
	//! Migrates the metadata of an older DuckLake version to this one
	void MigrateToCurrentVersion(Connection &conn, std::string version);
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

//! The field id of a column, as the FIELD_IDS option of a parquet write
//! takes it
Value MakeFieldId(Factory &factory, const DLColumn &column);

//===--------------------------------------------------------------------===//
// Partitioning, sorting and table options
//===--------------------------------------------------------------------===//
//! The partition keys of PARTITIONED BY, as SQL, against the columns of a table
std::vector<DLPartitionField> ParsePartitionKeys(const std::vector<std::string> &keys,
                                                 const std::vector<DLColumn> &columns);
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
// Functions
//===--------------------------------------------------------------------===//
//! The absolute path of a file of a metadata row aliased `file`, resolved
//! through the paths of the schema `s` and table `t` it belongs to
std::string FilePathSQL(const std::string &data_path, const std::string &file);
std::string CatalogArgument(TableFunction::BindReplaceInput &input);
std::optional<std::string> NamedArgument(TableFunction::BindReplaceInput &input, const std::string &name);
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
