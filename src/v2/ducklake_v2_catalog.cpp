#include "ducklake_v2.hpp"

#include <chrono>
#include <cmath>
#include <random>
#include <regex>
#include <thread>

#include <algorithm>

namespace ducklake_v2 {

//===--------------------------------------------------------------------===//
// Columns
//===--------------------------------------------------------------------===//
std::string DLColumn::DuckDBType() const {
	if (type == "struct") {
		std::string result = "STRUCT(";
		for (idx_t i = 0; i < children.size(); i++) {
			result += (i == 0 ? "" : ", ") + SQLIdentifier(children[i].name) + " " + children[i].DuckDBType();
		}
		return result + ")";
	}
	if (type == "list") {
		if (children.size() != 1) {
			throw InvalidInputException("DuckLake list column \"" + name + "\" must have one child");
		}
		return children[0].DuckDBType() + "[]";
	}
	if (type == "map") {
		if (children.size() != 2) {
			throw InvalidInputException("DuckLake map column \"" + name + "\" must have two children");
		}
		return "MAP(" + children[0].DuckDBType() + ", " + children[1].DuckDBType() + ")";
	}
	return FromDuckLakeType(type);
}

std::optional<std::string> DLColumn::DefaultSQL(Factory &factory) const {
	if (!default_value || default_value_type == "expression") {
		return default_value;
	}
	auto &text = *default_value;
	auto duckdb_type = DuckDBType();
	// a literal is typed by its column when the column type prints it the same
	try {
		auto parsed = factory.ParseType(duckdb_type);
		auto typed = Value::Create(factory, varchar_t(text)).Cast(factory, parsed);
		if (typed.ToText() == text) {
			switch (parsed.GetTypeId()) {
			case LogicalTypeId::INTEGER:
			case LogicalTypeId::BOOLEAN:
				return text;
			case LogicalTypeId::VARCHAR:
				return SQLString(text);
			case LogicalTypeId::TINYINT:
			case LogicalTypeId::SMALLINT:
			case LogicalTypeId::BIGINT:
			case LogicalTypeId::HUGEINT:
			case LogicalTypeId::UTINYINT:
			case LogicalTypeId::USMALLINT:
			case LogicalTypeId::UINTEGER:
			case LogicalTypeId::UBIGINT:
			case LogicalTypeId::UHUGEINT:
			case LogicalTypeId::FLOAT:
			case LogicalTypeId::DOUBLE:
			case LogicalTypeId::DECIMAL:
				return "CAST(" + text + " AS " + duckdb_type + ")";
			default:
				return "CAST(" + SQLString(text) + " AS " + duckdb_type + ")";
			}
		}
	} catch (...) {
	}
	return SQLString(text);
}

DLColumn MakeColumn(const std::string &name, const LogicalType &type, int64_t &next_id) {
	DLColumn column;
	column.id = next_id++;
	column.name = name;
	column.type = ToDuckLakeType(type);
	switch (type.GetTypeId()) {
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			column.children.push_back(MakeColumn(type.GetStructChildName(i), type.GetStructChildType(i), next_id));
		}
		break;
	case LogicalTypeId::LIST:
		column.children.push_back(MakeColumn("element", type.GetListChildType(), next_id));
		break;
	case LogicalTypeId::MAP:
		column.children.push_back(MakeColumn("key", type.GetMapKeyType(), next_id));
		column.children.push_back(MakeColumn("value", type.GetMapValueType(), next_id));
		break;
	default:
		break;
	}
	return column;
}

//===--------------------------------------------------------------------===//
// Catalog state
//===--------------------------------------------------------------------===//
std::shared_ptr<DLSchemaState> DLCatalogState::FindSchema(const std::string &name) const {
	auto lower = Lower(name);
	for (auto &schema : schemas) {
		if (!schema->dropped && Lower(schema->name) == lower) {
			return schema;
		}
	}
	return nullptr;
}

std::shared_ptr<DLTableState> DLCatalogState::FindTable(const DLSchemaState &schema, const std::string &name) const {
	auto lower = Lower(name);
	for (auto &table : tables) {
		if (!table->dropped && table->schema.get() == &schema && Lower(table->name) == lower) {
			return table;
		}
	}
	return nullptr;
}

std::shared_ptr<DLViewState> DLCatalogState::FindView(const DLSchemaState &schema, const std::string &name) const {
	auto lower = Lower(name);
	for (auto &view : views) {
		if (!view->dropped && view->schema.get() == &schema && Lower(view->name) == lower) {
			return view;
		}
	}
	return nullptr;
}

void CheckNotView(const DLCatalogState &catalog, const DLSchemaState *schema, const std::string &name) {
	if (schema && catalog.FindView(*schema, name)) {
		throw Exception(DUCKDB_V2_ERROR_DATABASE_CATALOG, "\"" + name + "\" is a View, not a table");
	}
}

std::shared_ptr<DLMacroState> DLCatalogState::FindMacro(const DLSchemaState &schema, const std::string &name,
                                                        bool table) const {
	auto lower = Lower(name);
	for (auto &macro : macros) {
		if (!macro->dropped && macro->schema.get() == &schema && macro->IsTableMacro() == table &&
		    Lower(macro->name) == lower) {
			return macro;
		}
	}
	return nullptr;
}

static bool IsStringDuckLakeType(const std::string &type) {
	return type == "varchar" || type == "json" || type == "blob";
}

std::string DLMacroState::ToSQL() const {
	std::string sql = "CREATE MACRO " + SQLIdentifier(name);
	for (idx_t i = 0; i < impls.size(); i++) {
		auto &impl = impls[i];
		sql += i == 0 ? "(" : ", (";
		for (idx_t p = 0; p < impl.parameters.size(); p++) {
			auto &parameter = impl.parameters[p];
			sql += (p == 0 ? "" : ", ") + SQLIdentifier(parameter.name);
			if (parameter.type != "unknown") {
				sql += " " + FromDuckLakeType(parameter.type);
			}
			auto &default_type = parameter.default_value_type;
			if (default_type == "expression") {
				sql += " := " + parameter.default_value;
			} else if (default_type == "null") {
				sql += " := NULL";
			} else if (default_type != "unknown") {
				// typed NULL defaults are stored as the text NULL
				if (parameter.default_value == "NULL" && !IsStringDuckLakeType(default_type)) {
					sql += " := NULL::" + FromDuckLakeType(default_type);
				} else {
					sql += " := " + SQLString(parameter.default_value) + "::" + FromDuckLakeType(default_type);
				}
			}
		}
		sql += impl.type == "table" ? ") AS TABLE " : ") AS ";
		sql += impl.sql;
	}
	return sql;
}

static std::string ResolvePath(const std::string &base, const std::string &path, bool is_relative) {
	return is_relative ? base + path : path;
}

static std::string DirectoryPath(std::string path) {
	if (!path.empty() && path.back() != '/') {
		path += '/';
	}
	return path;
}

//===--------------------------------------------------------------------===//
// Tables
//===--------------------------------------------------------------------===//
static VirtualTableInfo MakeTableInfo(Factory &factory, DuckLakeDatabase &database, const DLTableState &state) {
	VirtualTableInfo info(state.name);
	for (idx_t i = 0; i < state.columns.size(); i++) {
		auto &column = state.columns[i];
		info.AddColumn(column.name, factory.ParseType(column.DuckDBType()));
		if (!column.nulls_allowed) {
			info.SetColumnNotNull(i);
		}
		if (auto default_sql = column.DefaultSQL(factory)) {
			info.SetColumnDefault(i, *default_sql);
		}
		if (column.comment) {
			info.SetColumnComment(i, *column.comment);
		}
	}
	if (state.comment) {
		info.SetComment(*state.comment);
	}
	info.SetScanFunction(database.scan_function);
	auto filename = info.AddVirtualColumn("filename", factory.ParseType("VARCHAR"));
	auto position = info.AddVirtualColumn("file_row_number", factory.ParseType("BIGINT"));
	info.SetRowIdentity({filename, position});
	// computed by the reader from the values the scan gives for each file, see BindScan; a column of the same name
	// shadows them
	for (auto name : {"rowid", "snapshot_id"}) {
		if (!HasColumnNamed(state.columns, name)) {
			info.AddVirtualColumn(name, factory.ParseType("BIGINT"));
		}
	}
	return info;
}

std::optional<idx_t> DuckLakeTable::GetCardinality(CardinalityInput &input) {
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	// as the original, a table the transaction created or inserted into reports 0
	if (state->created || !state->new_files.empty()) {
		return 0;
	}
	auto counts = transaction.database.GetRecordCounts(transaction, input.GetContext());
	auto entry = counts.find(state->id);
	return entry == counts.end() ? 0 : static_cast<idx_t>(entry->second);
}

std::map<int64_t, int64_t> DuckLakeDatabase::GetRecordCounts(DuckLakeTransaction &transaction, Context &context) {
	auto snapshot = transaction.GetSnapshot(context).id;
	{
		std::lock_guard<std::mutex> guard(record_counts_lock);
		if (record_counts_snapshot == snapshot) {
			return record_counts;
		}
	}
	std::map<int64_t, int64_t> counts;
	for (auto &row : transaction.Query(context, "SELECT table_id, record_count FROM "
	                                            "{METADATA_CATALOG}.ducklake_table_stats")) {
		if (!row[0].IsNull() && !row[1].IsNull()) {
			counts[GetInt(row[0])] = GetInt(row[1]);
		}
	}
	std::lock_guard<std::mutex> guard(record_counts_lock);
	record_counts_snapshot = snapshot;
	record_counts = counts;
	return counts;
}

DuckLakeTable::DuckLakeTable(DuckLakeSchema &schema, const VirtualTableInfo &info,
                             std::shared_ptr<DLTableState> state_p)
    : VirtualTableEntry(schema, info), state(std::move(state_p)) {
}

//===--------------------------------------------------------------------===//
// Schemas
//===--------------------------------------------------------------------===//
DuckLakeSchema::DuckLakeSchema(DuckLakeDatabase &database, std::shared_ptr<DLSchemaState> state_p, int64_t snapshot)
    : VirtualSchemaEntry(database, state_p->name), state(std::move(state_p)), snapshot(snapshot) {
}

DuckLakeDatabase &DuckLakeSchema::GetDuckLakeDatabase() {
	return GetDatabase().Cast<DuckLakeDatabase>();
}

VirtualTableEntry &DuckLakeSchema::GetTableEntry(Context &context, const std::shared_ptr<DLTableState> &table) {
	auto entry = entries.find(table.get());
	if (entry != entries.end()) {
		return entry->second->Cast<VirtualTableEntry>();
	}
	auto info = MakeTableInfo(context.GetFactory(), GetDuckLakeDatabase(), *table);
	auto result = std::make_unique<DuckLakeTable>(*this, info, table);
	auto &ref = *result;
	entries[table.get()] = std::move(result);
	return ref;
}

VirtualViewEntry &DuckLakeSchema::GetViewEntry(const std::shared_ptr<DLViewState> &view) {
	auto entry = entries.find(view.get());
	if (entry != entries.end()) {
		return entry->second->Cast<VirtualViewEntry>();
	}
	VirtualViewInfo info(view->name, view->sql);
	for (auto &alias : view->aliases) {
		info.AddColumnAlias(alias);
	}
	if (view->comment) {
		info.SetComment(*view->comment);
	}
	for (auto &column : view->column_comments) {
		if (column.second) {
			info.SetColumnComment(column.first, *column.second);
		}
	}
	auto result = std::make_unique<VirtualViewEntry>(*this, info);
	auto &ref = *result;
	entries[view.get()] = std::move(result);
	return ref;
}

VirtualFunctionEntry &DuckLakeSchema::GetMacroEntry(const std::shared_ptr<DLMacroState> &macro) {
	auto entry = entries.find(macro.get());
	if (entry != entries.end()) {
		return entry->second->Cast<VirtualFunctionEntry>();
	}
	auto result = std::make_unique<VirtualFunctionEntry>(*this, macro->ToSQL());
	auto &ref = *result;
	entries[macro.get()] = std::move(result);
	return ref;
}

namespace {

struct DLBuiltInMacro {
	const char *name;
	const char *parameters;
	const char *body;
};

// The table macros of every schema, as the original DuckLake defines them
const DLBuiltInMacro DUCKLAKE_BUILT_IN_MACROS[] = {
    {"snapshots", "", "FROM ducklake_snapshots({CATALOG})"},
    {"current_snapshot", "", "FROM ducklake_current_snapshot({CATALOG})"},
    {"last_committed_snapshot", "", "FROM ducklake_last_committed_snapshot({CATALOG})"},
    {"table_info", "", "FROM ducklake_table_info({CATALOG})"},
    {"options", "", "FROM ducklake_options({CATALOG})"},
    {"settings", "", "FROM ducklake_settings({CATALOG})"},
    {"set_option", "option, value, table_name := NULL, \"schema\" := NULL",
     "FROM ducklake_set_option({CATALOG}, option, value, table_name => "
     "table_name, \"schema\" => \"schema\")"},
    {"set_commit_message", "author, commit_message, extra_info := NULL",
     "FROM ducklake_set_commit_message({CATALOG}, author, commit_message, "
     "extra_info => extra_info)"},
    {"merge_adjacent_files", "", "FROM ducklake_merge_adjacent_files({CATALOG})"},
    {"table_changes", "table_name, start_snapshot, end_snapshot",
     "FROM ducklake_table_changes({CATALOG}, {SCHEMA}, table_name, "
     "start_snapshot, end_snapshot)"},
    {"table_deletions", "table_name, start_snapshot, end_snapshot",
     "FROM ducklake_table_deletions({CATALOG}, {SCHEMA}, table_name, "
     "start_snapshot, end_snapshot)"},
    {"table_insertions", "table_name, start_snapshot, end_snapshot",
     "FROM ducklake_table_insertions({CATALOG}, {SCHEMA}, table_name, "
     "start_snapshot, end_snapshot)"},
};

std::string ReplaceAll(std::string text, const std::string &from, const std::string &to) {
	for (auto pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + to.size())) {
		text.replace(pos, from.size(), to);
	}
	return text;
}

} // namespace

VirtualFunctionEntry *DuckLakeSchema::GetBuiltInMacro(const std::string &name) {
	auto lower = Lower(name);
	auto cached = built_in_macros.find(lower);
	if (cached != built_in_macros.end()) {
		return cached->second.get();
	}
	for (auto &macro : DUCKLAKE_BUILT_IN_MACROS) {
		if (lower != macro.name) {
			continue;
		}
		auto body = ReplaceAll(macro.body, "{CATALOG}", SQLString(GetDuckLakeDatabase().name));
		body = ReplaceAll(body, "{SCHEMA}", SQLString(state->name));
		auto sql = std::string("CREATE MACRO ") + macro.name + "(" + macro.parameters + ") AS TABLE " + body;
		auto &entry = built_in_macros[lower] = std::make_unique<VirtualFunctionEntry>(*this, sql);
		return entry.get();
	}
	return nullptr;
}

VirtualFunctionEntry *DuckLakeSchema::FindFunction(FunctionFindInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto name = std::string(input.GetName());
	auto table = input.GetKind() == FunctionNamespace::TABLE;
	auto &catalog = transaction.GetCatalogAt(context, snapshot);
	if (auto macro = catalog.FindMacro(*state, name, table)) {
		return &GetMacroEntry(macro);
	}
	return table ? GetBuiltInMacro(name) : nullptr;
}

void DuckLakeSchema::ListFunctions(FunctionListInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto &catalog = transaction.GetCatalogAt(context, snapshot);
	for (auto &macro : catalog.macros) {
		if (!macro->dropped && macro->schema == state) {
			input.Add(GetMacroEntry(macro));
		}
	}
}

namespace {

bool IsLiteralSQL(const std::string &sql) {
	// a constant, or a constant cast to a type, e.g. NULL::DATE as CAST(NULL AS
	// DATE)
	static const std::regex LITERAL(
	    R"(^(-?[0-9]+(\.[0-9]+)?|'([^']|'')*'|NULL|true|false|)"
	    R"(CAST\((-?[0-9]+(\.[0-9]+)?|'([^']|'')*'|NULL|true|false) AS [A-Za-z_ ]+(\([0-9, ]+\))?\))$)",
	    std::regex::icase);
	return std::regex_match(sql, LITERAL);
}

NotImplementedException NonLiteralAddColumnDefault() {
	return NotImplementedException("We cannot add a column with a non-literal default value. Add the column and "
	                               "then explicitly set the default for new values using \"ALTER ... SET DEFAULT\"");
}

} // namespace

//! Sets the default of a column from its SQL: a literal is kept as its value text. `initial` also sets the default
//! of the existing rows; `add_column` refuses a default that is not a literal.
static void SetColumnDefault(Context &context, DLColumn &column, std::optional<std::string_view> default_sql,
                             bool initial, bool add_column) {
	if (!default_sql) {
		column.default_value.reset();
		column.default_value_type = "literal";
		return;
	}
	if (column.type == "struct" || column.type == "list" || column.type == "map") {
		auto name = column.type == "struct" ? "STRUCT" : column.type == "list" ? "LIST" : "MAP";
		throw NotImplementedException(std::string("Default value for ") + name + " type not supported");
	}
	auto sql = std::string(*default_sql);
	std::vector<std::vector<Value>> rows;
	if (IsLiteralSQL(sql)) {
		// a literal whose cast fails is an expression, which fails when a row uses it
		try {
			auto conn = context.Connect();
			rows = FetchAll(conn.Execute("SELECT (" + sql + ")::VARCHAR, CAST((" + sql + ") AS " +
			                             column.DuckDBType() + ")::VARCHAR"));
		} catch (std::exception &) {
			rows.clear();
		}
	}
	if (rows.empty()) {
		if (add_column) {
			throw NonLiteralAddColumnDefault();
		}
		column.default_value = sql;
		column.default_value_type = "expression";
		return;
	}
	column.default_value_type = "literal";
	column.default_value.reset();
	if (!rows[0][0].IsNull()) {
		column.default_value = GetText(rows[0][0]);
	}
	if (initial) {
		column.initial_default.reset();
		if (!rows[0][1].IsNull()) {
			column.initial_default = GetText(rows[0][1]);
		}
	}
}

VirtualFunctionEntry &DuckLakeSchema::CreateMacro(MacroCreateInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("CREATE MACRO");
	auto &catalog = transaction.GetCatalog(context);
	auto macro = std::make_shared<DLMacroState>();
	macro->schema = state;
	macro->name = std::string(input.GetName());
	macro->created = true;
	auto type = input.IsTableMacro() ? "table" : "scalar";
	for (idx_t o = 0; o < input.GetOverloadCount(); o++) {
		DLMacroImpl impl;
		impl.type = type;
		impl.sql = std::string(input.GetBody(o));
		for (idx_t i = 0; i < input.GetParameterCount(o); i++) {
			DLMacroParameter parameter;
			parameter.name = std::string(input.GetParameterName(o, i));
			auto &version = GetDuckLakeDatabase().version;
			auto unsupported = [&](const std::string &feature) {
				throw InvalidInputException("DuckLake " + version + " does not support " + feature +
				                            " - attach with AUTOMATIC_MIGRATION set to TRUE to migrate the catalog to "
				                            "a newer version");
			};
			bool v1_1 = GetDuckLakeDatabase().SupportsV1_1();
			if (auto parameter_type = input.GetParameterType(o, i)) {
				CheckTypeForVersion(version, *parameter_type);
				parameter.type = ToDuckLakeType(*parameter_type);
				if (!v1_1 && (parameter.type == "struct" || parameter.type == "list" || parameter.type == "map")) {
					unsupported("nested macro parameter types");
				}
			}
			if (auto default_sql = input.GetParameterDefault(o, i)) {
				auto sql = std::string(*default_sql);
				if (Lower(sql) == "null") {
					if (!v1_1) {
						unsupported("the NULL type");
					}
					parameter.default_value_type = "null";
				} else if (IsLiteralSQL(sql)) {
					// a literal is stored as its value and type
					auto rows = transaction.Query(context, "SELECT (" + sql + ")::VARCHAR, typeof(" + sql + ")");
					if (!v1_1 && rows[0][0].IsNull()) {
						unsupported("the NULL type");
					}
					parameter.default_value = rows[0][0].IsNull() ? "NULL" : GetText(rows[0][0]);
					parameter.default_value_type = ToDuckLakeType(context.GetFactory().ParseType(GetText(rows[0][1])));
				} else {
					if (!v1_1) {
						unsupported("macro parameter defaults that are not scalar constants");
					}
					parameter.default_value = sql;
					parameter.default_value_type = "expression";
				}
			}
			impl.parameters.push_back(std::move(parameter));
		}
		macro->impls.push_back(std::move(impl));
	}
	catalog.macros.push_back(macro);
	return GetMacroEntry(macro);
}

void DuckLakeSchema::DropFunction(VirtualFunctionEntry &function, FunctionDropInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto &catalog = transaction.GetCatalog(context);
	for (auto &macro : catalog.macros) {
		auto entry = entries.find(macro.get());
		if (entry != entries.end() && entry->second.get() == &function) {
			transaction.CheckWritable("DROP MACRO");
			macro->dropped = true;
			return;
		}
	}
	throw InvalidInputException("Cannot drop the DuckLake built-in function \"" + std::string(function.GetName()) +
	                            "\"");
}

void DuckLakeSchema::Invalidate(const void *object) {
	auto entry = entries.find(object);
	if (entry != entries.end()) {
		graveyard.push_back(std::move(entry->second));
		entries.erase(entry);
	}
}

VirtualCatalogEntry *DuckLakeSchema::FindTable(TableFindInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto name = std::string(input.GetName());
	auto at_clause = input.GetAtClause();
	auto at_snapshot = at_clause ? transaction.ResolveAtClause(context, *at_clause) : snapshot;
	auto &catalog = transaction.GetCatalogAt(context, at_snapshot);
	auto schema_state = at_snapshot == snapshot ? state : catalog.FindSchema(state->name);
	if (!schema_state) {
		return nullptr;
	}
	if (auto table = catalog.FindTable(*schema_state, name)) {
		return &GetTableEntry(context, table);
	}
	if (auto view = catalog.FindView(*schema_state, name)) {
		return &GetViewEntry(view);
	}
	return nullptr;
}

void DuckLakeSchema::ListTables(TableListInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto &catalog = transaction.GetCatalogAt(context, snapshot);
	if (input.GetKind() == TableListInput::Kind::TABLE) {
		for (auto &table : catalog.tables) {
			if (!table->dropped && table->schema == state) {
				input.Add(GetTableEntry(context, table));
			}
		}
	}
	for (auto &view : catalog.views) {
		if (!view->dropped && view->schema == state) {
			input.Add(GetViewEntry(view));
		}
	}
}

static std::shared_ptr<DLTableState> NewTable(DuckLakeTransaction &transaction, const DLSchemaState &schema,
                                              const std::string &name) {
	auto table = std::make_shared<DLTableState>();
	table->uuid = GenerateUUID();
	table->name = name;
	table->created = true;
	if (!transaction.pending_create_table_as_path.empty()) {
		table->path = transaction.pending_create_table_as_path;
		transaction.pending_create_table_as_path.clear();
	} else {
		table->path = schema.path + name + "/";
	}
	table->stored_path = table->path.substr(schema.path.size());
	table->files_loaded = true;
	return table;
}

VirtualTableEntry &DuckLakeSchema::CreateTable(TableCreateInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("CREATE TABLE");
	if (input.GetConstraintCount() > 0) {
		throw NotImplementedException("DuckLake does not support constraints other than NOT NULL: " +
		                              std::string(input.GetConstraint(0)));
	}
	auto &catalog = transaction.GetCatalog(context);
	auto table = NewTable(transaction, *state, std::string(input.GetName()));
	table->schema = state;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		if (input.GetColumnGenerated(i)) {
			throw NotImplementedException("DuckLake does not support generated columns");
		}
		CheckReservedColumnName(transaction, context, std::string(input.GetColumnName(i)), state->id, -1);
		CheckTypeForVersion(GetDuckLakeDatabase().version, input.GetColumnType(i));
		auto column = MakeColumn(std::string(input.GetColumnName(i)), input.GetColumnType(i), table->next_column_id);
		column.nulls_allowed = !input.IsColumnNotNull(i);
		SetColumnDefault(context, column, input.GetColumnDefault(i), true, false);
		table->columns.push_back(std::move(column));
	}
	auto partition = ParsePartitionKeys(input.GetKeys(TableClause::PARTITIONED_BY), table->columns,
	                                    GetDuckLakeDatabase().version);
	if (!partition.empty()) {
		table->SetPartition(std::move(partition));
	}
	auto sort = ParseSortKeys(input.GetKeys(TableClause::SORTED_BY), table->columns);
	if (!sort.empty()) {
		table->SetSort(std::move(sort));
	}
	auto options = input.GetOptions();
	if (!options.empty()) {
		auto conn = context.Connect();
		for (auto &option : ParseTableOptions(conn, options)) {
			table->pending_options[option.first] = option.second;
		}
	}
	table->schema_version_changed = true;
	catalog.tables.push_back(table);
	return GetTableEntry(context, table);
}

VirtualViewEntry &DuckLakeSchema::CreateView(ViewCreateInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("CREATE VIEW");
	auto &catalog = transaction.GetCatalog(context);
	auto view = std::make_shared<DLViewState>();
	view->uuid = GenerateUUID();
	view->schema = state;
	view->name = std::string(input.GetName());
	view->sql = std::string(input.GetQuery());
	for (idx_t i = 0; i < input.GetColumnAliasCount(); i++) {
		view->aliases.emplace_back(input.GetColumnAlias(i));
	}
	view->created = true;
	catalog.views.push_back(view);
	return GetViewEntry(view);
}

void DuckLakeSchema::DropTable(VirtualTableEntry &table, TableDropInput &input) {
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("DROP TABLE");
	auto &ducklake_table = table.Cast<DuckLakeTable>();
	auto &state = *ducklake_table.state;
	// the rows and deletes the transaction wrote go with the table
	transaction.RemoveUncommittedFiles(input.GetContext(), state);
	state.new_files.clear();
	state.new_deletes.clear();
	state.dropped = true;
}

void DuckLakeSchema::AlterView(VirtualViewEntry &view, TableAlterInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("ALTER VIEW");
	auto &catalog = transaction.GetCatalog(context);
	for (auto &state_view : catalog.views) {
		auto entry = entries.find(state_view.get());
		if (entry == entries.end() || entry->second.get() != &view) {
			continue;
		}
		if (!state_view->created && !state_view->committed_name) {
			state_view->committed_name = state_view->name;
		}
		state_view->name = std::string(input.GetNewName());
		Invalidate(state_view.get());
		return;
	}
	throw InvalidInputException("DuckLake view \"" + std::string(view.GetName()) + "\" is not of this transaction");
}

void DuckLakeSchema::DropView(VirtualViewEntry &view, ViewDropInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("DROP VIEW");
	auto &catalog = transaction.GetCatalog(context);
	for (auto &state_view : catalog.views) {
		auto entry = entries.find(state_view.get());
		if (entry != entries.end() && entry->second.get() == &view) {
			state_view->dropped = true;
			return;
		}
	}
	throw InvalidInputException("DuckLake view \"" + std::string(view.GetName()) + "\" is not of this transaction");
}

void DuckLakeSchema::PlanCreateTableAs(ModifyPlanInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("CREATE TABLE AS");
	// the table does not exist yet: its files go to a directory of its own, which
	// the table then takes as its path
	auto directory = state->path + "ducklake-" + GenerateUUID() + "/";
	std::vector<DLColumn> columns;
	int64_t next_id = 1;
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto name = std::string(input.GetColumnName(i));
		CheckReservedColumnName(transaction, context, name, state->id, -1);
		CheckTypeForVersion(GetDuckLakeDatabase().version, input.GetColumnType(i));
		columns.push_back(MakeColumn(name, input.GetColumnType(i), next_id));
	}
	DLWriteLayout layout;
	layout.partition = ParsePartitionKeys(input.GetKeys(TableClause::PARTITIONED_BY), columns,
	                                      GetDuckLakeDatabase().version);
	layout.partition_id = PENDING_PARTITION_ID;
	layout.sort = ParseSortKeys(input.GetKeys(TableClause::SORTED_BY), columns);
	std::map<std::string, std::optional<std::string>> options;
	auto with_options = input.GetOptions();
	if (!with_options.empty()) {
		auto conn = context.Connect();
		for (auto &option : ParseTableOptions(conn, with_options)) {
			options[option.first] = option.second;
		}
	}
	layout.pending_options = &options;
	PlanParquetWrite(input, context, transaction, directory, columns, state->id, -1, layout);
	auto limit = GetInliningLimit(transaction, context, std::string(input.GetTableName()), columns, state->id, -1,
	                              &options, true);
	if (limit > 0) {
		input.SetInlineRowLimit(limit);
	}
	transaction.pending_create_table_as_path = directory;
}

//! The field at `path` (column first) of the columns of a table, or null
static DLColumn *FindField(std::vector<DLColumn> &columns, const std::vector<std::string_view> &path, idx_t depth = 0) {
	auto lower = Lower(std::string(path[depth]));
	for (auto &column : columns) {
		if (Lower(column.name) == lower) {
			return depth + 1 == path.size() ? &column : FindField(column.children, path, depth + 1);
		}
	}
	return nullptr;
}

//! Whether a value of DuckLake type `source` widens losslessly to `target`
static bool IsWideningPromotion(const std::string &source, const std::string &target) {
	static const char *const PROMOTIONS[][2] = {
	    {"int8", "int16"},       {"int8", "int32"},           {"int8", "int64"},      {"int16", "int32"},
	    {"int16", "int64"},      {"int32", "int64"},          {"uint8", "uint16"},    {"uint8", "uint32"},
	    {"uint8", "uint64"},     {"uint8", "int16"},          {"uint8", "int32"},     {"uint8", "int64"},
	    {"uint16", "uint32"},    {"uint16", "uint64"},        {"uint16", "int32"},    {"uint16", "int64"},
	    {"uint32", "uint64"},    {"uint32", "int64"},         {"int8", "int128"},     {"int16", "int128"},
	    {"int32", "int128"},     {"int64", "int128"},         {"uint8", "int128"},    {"uint16", "int128"},
	    {"uint32", "int128"},    {"uint64", "int128"},        {"uint8", "uint128"},   {"uint16", "uint128"},
	    {"uint32", "uint128"},   {"uint64", "uint128"},       {"float32", "float64"}, {"date", "timestamp"},
	    {"date", "timestamptz"}, {"timestamp", "timestamptz"}};
	for (auto &promotion : PROMOTIONS) {
		if (source == promotion[0] && target == promotion[1]) {
			return true;
		}
	}
	return false;
}

//! Whether DuckDB's implicit casts widen the source type to the target, as the original allows a type change: the
//! common type of both is the target
static bool IsImplicitPromotion(Connection *conn, const std::string &source_sql, const std::string &target_sql) {
	if (!conn) {
		return false;
	}
	try {
		auto rows = FetchAll(conn->Execute("SELECT typeof([NULL::" + source_sql + ", NULL::" + target_sql +
		                                   "][1]) = typeof(NULL::" + target_sql + ")"));
		return !rows.empty() && rows[0][0].ToText() == "true";
	} catch (...) {
		return false;
	}
}

//! Changes `column` to `type`: the fields that stay keep their ids (matched by
//! name), new ones are numbered from next_id and the others are dropped.
//! Returns whether anything changed.
static bool EvolveColumn(DLColumn &column, const LogicalType &type, int64_t &next_id, Connection *conn) {
	auto new_type = ToDuckLakeType(type);
	auto type_id = type.GetTypeId();
	bool nested = type_id == LogicalTypeId::STRUCT || type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::MAP;
	if (nested != !column.children.empty() || (nested && new_type != column.type)) {
		throw InvalidInputException("Cannot change type of column " + column.name + " from " + column.DuckDBType() +
		                            " to " + type.ToText());
	}
	if (!nested) {
		if (new_type == column.type) {
			return false;
		}
		if (!IsWideningPromotion(column.type, new_type) &&
		    !IsImplicitPromotion(conn, column.DuckDBType(), type.ToText())) {
			throw InvalidInputException("Cannot change type of column " + column.name + " from " + column.DuckDBType() +
			                            " to " + type.ToText() + " - only widening type promotions are allowed");
		}
		column.type = new_type;
		return true;
	}
	bool changed = false;
	if (type_id == LogicalTypeId::LIST) {
		return EvolveColumn(column.children[0], type.GetListChildType(), next_id, conn);
	}
	if (type_id == LogicalTypeId::MAP) {
		changed = EvolveColumn(column.children[0], type.GetMapKeyType(), next_id, conn);
		return EvolveColumn(column.children[1], type.GetMapValueType(), next_id, conn) || changed;
	}
	// the existing fields keep their order, and new fields go after them
	std::vector<DLColumn> children;
	std::vector<DLColumn> new_children;
	std::vector<bool> kept(column.children.size(), false);
	for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
		auto name = type.GetStructChildName(i);
		auto lower = Lower(name);
		auto existing = std::find_if(column.children.begin(), column.children.end(),
		                             [&](const DLColumn &child) { return Lower(child.name) == lower; });
		if (existing == column.children.end()) {
			new_children.push_back(MakeColumn(name, type.GetStructChildType(i), next_id));
			changed = true;
			continue;
		}
		auto index = static_cast<idx_t>(existing - column.children.begin());
		kept[index] = true;
		changed = EvolveColumn(*existing, type.GetStructChildType(i), next_id, conn) || changed;
	}
	for (idx_t i = 0; i < column.children.size(); i++) {
		if (kept[i]) {
			children.push_back(std::move(column.children[i]));
		} else {
			changed = true;
		}
	}
	for (auto &child : new_children) {
		children.push_back(std::move(child));
	}
	column.children = std::move(children);
	return changed;
}

void DuckLakeSchema::AlterTable(VirtualTableEntry &table, TableAlterInput &input) {
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("ALTER TABLE");
	auto &state_table = *table.Cast<DuckLakeTable>().state;
	if (!state_table.created && !state_table.committed_saved) {
		state_table.committed_saved = true;
		state_table.committed_name = state_table.name;
		state_table.committed_columns = state_table.columns;
	}
	auto find_column = [&](std::string_view name) {
		auto lower = Lower(std::string(name));
		for (idx_t i = 0; i < state_table.columns.size(); i++) {
			if (Lower(state_table.columns[i].name) == lower) {
				return i;
			}
		}
		throw InvalidInputException("Table \"" + state_table.name + "\" does not have a column named \"" +
		                            std::string(name) + "\"");
	};
	auto find_field = [&]() -> DLColumn & {
		auto path = input.GetColumnPath();
		auto field = FindField(state_table.columns, path);
		if (!field) {
			throw InvalidInputException("Table \"" + state_table.name + "\" has no field \"" +
			                            std::string(path.back()) + "\"");
		}
		return *field;
	};
	auto kind = input.GetKind();
	switch (kind) {
	case Alteration::SET_PARTITIONED_BY: {
		std::vector<std::string> keys;
		for (auto &key : input.GetKeys()) {
			keys.emplace_back(key);
		}
		auto partition = ParsePartitionKeys(keys, state_table.columns, GetDuckLakeDatabase().version);
		if (partition == state_table.partition) {
			return;
		}
		// partitioning relies on the bounds of the column to prune files
		auto skipped = transaction.GetSkippedStatsFields(input.GetContext(), state_table);
		for (auto &field : partition) {
			if (skipped.count(field.column_id)) {
				std::string column_name = std::to_string(field.column_id);
				for (auto &column : state_table.columns) {
					if (column.id == field.column_id) {
						column_name = column.name;
					}
				}
				throw InvalidInputException("Cannot partition by column \"" + column_name +
				                            "\" - it is listed in the 'skip_stats_columns' option of table \"" +
				                            state_table.name + "\"");
			}
		}
		state_table.SetPartition(std::move(partition));
		state_table.schema_version_changed = true;
		return;
	}
	case Alteration::SET_SORTED_BY: {
		std::vector<std::string> keys;
		for (auto &key : input.GetKeys()) {
			keys.emplace_back(key);
		}
		auto sort = ParseSortKeys(keys, state_table.columns);
		if (sort == state_table.sort) {
			return;
		}
		state_table.SetSort(std::move(sort));
		return;
	}
	case Alteration::SET_OPTIONS: {
		auto conn = input.GetContext().Connect();
		for (auto &option : ParseTableOptions(conn, input.GetOptions())) {
			state_table.pending_options[option.first] = option.second;
		}
		return;
	}
	case Alteration::RESET_OPTIONS: {
		auto names = input.GetOptionNames();
		CheckResetOptions(names);
		for (auto &name : names) {
			state_table.pending_options[Lower(name)] = std::nullopt;
		}
		return;
	}
	case Alteration::RENAME_TABLE:
		state_table.name = std::string(input.GetNewName());
		break;
	case Alteration::RENAME_COLUMN: {
		auto &column = state_table.columns[find_column(input.GetColumnName())];
		auto new_name = std::string(input.GetNewName());
		CheckReservedColumnName(transaction, input.GetContext(), new_name, state->id, state_table.id);
		for (auto &field : state_table.sort) {
			auto renamed = RenameColumnReferences(field.expression, column.name, new_name);
			if (renamed != field.expression) {
				if (!state_table.sort_changed) {
					state_table.committed_sort = state_table.sort;
					state_table.sort_changed = true;
				}
				field.expression = std::move(renamed);
			}
		}
		column.name = std::move(new_name);
		break;
	}
	case Alteration::ADD_COLUMN: {
		CheckReservedColumnName(transaction, input.GetContext(), std::string(input.GetNewName()), state->id,
		                        state_table.id);
		CheckTypeForVersion(GetDuckLakeDatabase().version, input.GetColumnType());
		auto column = MakeColumn(std::string(input.GetNewName()), input.GetColumnType(), state_table.next_column_id);
		SetColumnDefault(input.GetContext(), column, input.GetColumnDefault(), true, true);
		state_table.columns.push_back(std::move(column));
		break;
	}
	case Alteration::DROP_COLUMN: {
		auto index = find_column(input.GetColumnName());
		if (state_table.columns.size() == 1) {
			throw InvalidInputException("Cannot drop the last column of table \"" + state_table.name + "\"");
		}
		CheckDropColumn(state_table, state_table.columns[index]);
		state_table.columns.erase(state_table.columns.begin() + static_cast<std::ptrdiff_t>(index));
		break;
	}
	case Alteration::SET_COLUMN_TYPE: {
		if (input.GetUsingExpression()) {
			throw NotImplementedException("Column type cannot be modified using an expression");
		}
		auto &column = find_field();
		auto evolved = column;
		CheckTypeForVersion(GetDuckLakeDatabase().version, input.GetColumnType());
		auto conn = input.GetContext().Connect();
		if (!EvolveColumn(evolved, input.GetColumnType(), state_table.next_column_id, &conn)) {
			return;
		}
		column = std::move(evolved);
		break;
	}
	case Alteration::SET_COLUMN_DEFAULT: {
		if (input.GetColumnPath().size() > 1) {
			throw NotImplementedException("Setting a default value on a nested field is not yet supported");
		}
		auto &column = find_field();
		// a column added in this transaction only takes a default that ADD COLUMN takes
		bool added = false;
		if (!state_table.created) {
			added = std::none_of(state_table.committed_columns.begin(), state_table.committed_columns.end(),
			                     [&](const DLColumn &committed) { return committed.id == column.id; });
		}
		SetColumnDefault(input.GetContext(), column, input.GetColumnDefault(), false, added);
		break;
	}
	case Alteration::SET_COLUMN_NOT_NULL:
	case Alteration::DROP_COLUMN_NOT_NULL: {
		bool not_null = kind == Alteration::SET_COLUMN_NOT_NULL;
		if (input.GetColumnPath().size() > 1) {
			throw NotImplementedException(std::string(not_null ? "Setting" : "Dropping") +
			                              " a NOT NULL constraint on a nested field is not yet supported");
		}
		auto &column = find_field();
		if (column.nulls_allowed != not_null) {
			return;
		}
		if (not_null) {
			auto conn = input.GetContext().ConnectInTransaction();
			auto &database = GetDuckLakeDatabase();
			auto rows = FetchAll(conn.Execute("SELECT count(*) FROM " + SQLIdentifier(database.name) + "." +
			                                  SQLIdentifier(state->name) + "." + SQLIdentifier(state_table.name) +
			                                  " WHERE " + SQLIdentifier(column.name) + " IS NULL"));
			if (GetInt(rows[0][0], 0) > 0) {
				throw InvalidInputException("Cannot SET NOT NULL on column " + column.name +
				                            " - the column has NULL values");
			}
		}
		column.nulls_allowed = !not_null;
		break;
	}
	case Alteration::ADD_FIELD: {
		auto &parent = find_field();
		auto field = MakeColumn(std::string(input.GetNewName()), input.GetColumnType(), state_table.next_column_id);
		SetColumnDefault(input.GetContext(), field, input.GetColumnDefault(), true, true);
		parent.children.push_back(std::move(field));
		break;
	}
	case Alteration::DROP_FIELD: {
		auto path = input.GetColumnPath();
		auto parent_path = path;
		parent_path.pop_back();
		auto parent = FindField(state_table.columns, parent_path);
		auto lower = Lower(std::string(path.back()));
		bool found = false;
		for (idx_t i = 0; parent && i < parent->children.size(); i++) {
			if (Lower(parent->children[i].name) == lower) {
				parent->children.erase(parent->children.begin() + static_cast<std::ptrdiff_t>(i));
				found = true;
				break;
			}
		}
		if (!found) {
			throw InvalidInputException("Table \"" + state_table.name + "\" has no field \"" +
			                            std::string(path.back()) + "\"");
		}
		break;
	}
	case Alteration::RENAME_FIELD:
		find_field().name = std::string(input.GetNewName());
		break;
	default:
		throw NotImplementedException("DuckLake on the stable C++ API does not support this ALTER TABLE yet");
	}
	state_table.altered = true;
	state_table.schema_version_changed = true;
	Invalidate(&state_table);
}

//! Keeps the comment a COMMENT ON sets, written with the commit
void DuckLakeSchema::SetComment(VirtualCatalogEntry &entry, CommentInput &input) {
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("COMMENT ON");
	auto &catalog = transaction.GetCatalog(input.GetContext());
	std::optional<std::string> comment;
	if (auto text = input.GetComment()) {
		comment = std::string(*text);
	}
	auto column_name = input.GetColumnName();
	for (auto &state_table : catalog.tables) {
		auto found = entries.find(state_table.get());
		if (found == entries.end() || found->second.get() != &entry) {
			continue;
		}
		if (column_name) {
			auto lower = Lower(std::string(*column_name));
			for (auto &column : state_table->columns) {
				if (Lower(column.name) == lower) {
					column.comment = comment;
					column.comment_changed = true;
				}
			}
		} else {
			state_table->comment = comment;
			state_table->comment_changed = true;
		}
		Invalidate(state_table.get());
		return;
	}
	for (auto &state_view : catalog.views) {
		auto found = entries.find(state_view.get());
		if (found == entries.end() || found->second.get() != &entry) {
			continue;
		}
		if (column_name) {
			if (!GetDuckLakeDatabase().SupportsV1_1()) {
				throw InvalidInputException("DuckLake 1.0 does not support COMMENT ON COLUMN for views");
			}
			auto name = std::string(*column_name);
			for (auto &entry : state_view->column_comments) {
				if (Lower(entry.first) == Lower(name)) {
					name = entry.first;
				}
			}
			state_view->column_comments[name] = comment;
			state_view->changed_column_comments.insert(name);
		} else {
			state_view->comment = comment;
			state_view->view_comment_changed = true;
		}
		state_view->comment_changed = true;
		Invalidate(state_view.get());
		return;
	}
	throw InvalidInputException("DuckLake entry \"" + std::string(entry.GetName()) + "\" is not of this transaction");
}

//===--------------------------------------------------------------------===//
// Transactions
//===--------------------------------------------------------------------===//
DuckLakeTransaction::DuckLakeTransaction(DuckLakeDatabase &database, bool read_only)
    : database(database), read_only(read_only), inlined_key(GenerateUUID()) {
	std::lock_guard<std::mutex> guard(database.transactions_lock);
	database.written_files[this];
}

DuckLakeTransaction::~DuckLakeTransaction() {
	RemoveInlinedBuffers(inlined_key);
	std::lock_guard<std::mutex> guard(database.transactions_lock);
	database.written_files.erase(this);
}

void DuckLakeTransaction::NoteWrittenFile(const std::string &path) {
	if (path.empty() || path.rfind("ducklake-inlined://", 0) == 0) {
		return;
	}
	std::lock_guard<std::mutex> guard(database.transactions_lock);
	database.written_files[this].insert(path);
}

void DuckLakeTransaction::NoteWrittenFiles(const std::vector<DLFile> &files) {
	for (auto &file : files) {
		if (!file.inlined) {
			NoteWrittenFile(file.path);
		}
	}
}

std::vector<std::string> DuckLakeDatabase::GetWrittenFiles() {
	std::lock_guard<std::mutex> guard(transactions_lock);
	std::vector<std::string> result;
	for (auto &entry : written_files) {
		result.insert(result.end(), entry.second.begin(), entry.second.end());
	}
	return result;
}

void DuckLakeTransaction::CheckWritable(const char *operation) {
	if (read_only || database.read_only) {
		throw InvalidInputException(std::string("Cannot ") + operation + " in the read-only DuckLake \"" +
		                            database.name + "\"");
	}
}

Connection &DuckLakeTransaction::GetConnection(Context &context) {
	if (!conn) {
		conn.emplace(context.Connect());
		conn->Execute("BEGIN TRANSACTION").Drain();
	}
	return *conn;
}

std::set<int64_t> DuckLakeTransaction::GetSkippedStatsFields(Context &context, const DLTableState &table) {
	if (table.id < 0) {
		return {};
	}
	// a field id names a different column in each table, so only the table's own row applies
	auto rows = Query(context, "SELECT value FROM {METADATA_CATALOG}.ducklake_metadata WHERE key = 'skip_stats_columns' "
	                           "AND scope = 'table' AND scope_id = " +
	                               std::to_string(table.id));
	std::set<int64_t> result;
	for (auto &row : rows) {
		auto fields = SkippedStatsFields(GetText(row[0]), table.columns);
		result.insert(fields.begin(), fields.end());
	}
	return result;
}

//! Logs a metadata query under the DuckLakeMetadata log type, as the original does
static void LogMetadataQuery(Context &context, const std::string &catalog, const std::string &query,
                             std::chrono::steady_clock::time_point start) {
	if (!context.ShouldLog(LogLevel::LOG_DEBUG, METADATA_LOG_TYPE)) {
		return;
	}
	auto elapsed = std::chrono::steady_clock::now() - start;
	auto elapsed_ms = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
	auto &factory = context.GetFactory();
	std::vector<std::pair<std::string, Value>> fields;
	fields.emplace_back("catalog", Value::Create(factory, varchar_t(catalog)));
	fields.emplace_back("query", Value::Create(factory, varchar_t(query)));
	fields.emplace_back("elapsed_ms", Value::Create(factory, elapsed_ms));
	context.Log(LogLevel::LOG_DEBUG, Value::CreateStruct(factory, fields).ToText(), METADATA_LOG_TYPE);
}

std::vector<std::vector<Value>> DuckLakeTransaction::Query(Context &context, const std::string &sql) {
	auto &connection = GetConnection(context);
	auto query = database.Format(sql);
	auto start = std::chrono::steady_clock::now();
	auto rows = FetchAll(connection.Execute(query));
	LogMetadataQuery(context, database.name, query, start);
	return rows;
}

std::vector<std::vector<Value>> DuckLakeTransaction::Query(Context &context, const std::string &sql,
                                                           const std::vector<Value> &params) {
	auto &connection = GetConnection(context);
	auto query = database.Format(sql);
	auto start = std::chrono::steady_clock::now();
	auto statement = connection.ParseSQL(query).Next();
	auto rows = FetchAll(connection.Execute(statement, params));
	LogMetadataQuery(context, database.name, query, start);
	return rows;
}

std::vector<std::vector<Value>>
DuckLakeTransaction::QueryWithCollection(Context &context, const std::string &sql, const std::string &name,
                                         const ColumnDataCollection &collection,
                                         const std::vector<std::string> &column_names) {
	auto &connection = GetConnection(context);
	auto query = database.Format(sql);
	auto start = std::chrono::steady_clock::now();
	auto statement = connection.ParseSQL(query).Next();
	statement.AddCollection(name, collection, column_names);
	auto rows = FetchAll(connection.Execute(statement));
	LogMetadataQuery(context, database.name, query, start);
	return rows;
}

const DLSnapshot &DuckLakeTransaction::GetSnapshot(Context &context) {
	if (snapshot_loaded) {
		return snapshot;
	}
	std::string filter = "snapshot_id = (SELECT max(snapshot_id) FROM "
	                     "{METADATA_CATALOG}.ducklake_snapshot)";
	if (database.pinned_version) {
		filter = "snapshot_id = " + *database.pinned_version;
	} else if (database.pinned_time) {
		filter = "snapshot_id = (SELECT max(snapshot_id) FROM "
		         "{METADATA_CATALOG}.ducklake_snapshot WHERE "
		         "snapshot_time <= " +
		         SQLString(*database.pinned_time) + "::TIMESTAMPTZ)";
	}
	auto rows = Query(context, "SELECT snapshot_id, schema_version, next_catalog_id, next_file_id FROM "
	                           "{METADATA_CATALOG}.ducklake_snapshot WHERE " +
	                               filter);
	if (rows.empty()) {
		throw InvalidInputException("No snapshot found in DuckLake");
	}
	snapshot.id = GetInt(rows[0][0]);
	snapshot.schema_version = GetInt(rows[0][1]);
	snapshot.next_catalog_id = GetInt(rows[0][2]);
	snapshot.next_file_id = GetInt(rows[0][3]);
	snapshot_loaded = true;
	return snapshot;
}

int64_t DuckLakeTransaction::ResolveAtClause(Context &context, const AtClause &at_clause) {
	auto unit = Lower(std::string(at_clause.GetUnit()));
	if (unit != "version" && unit != "timestamp") {
		throw InvalidInputException("Unsupported AT clause unit - " + unit);
	}
	return ResolveSnapshot(context, unit, at_clause.GetValue(), false);
}

int64_t DuckLakeTransaction::ResolveSnapshot(Context &context, const std::string &unit, const Value &value,
                                             bool lower_bound) {
	// like the original, only the snapshots the transaction can see are found
	auto visible = " AND snapshot_id <= " + std::to_string(GetSnapshot(context).id);
	std::vector<std::vector<Value>> rows;
	if (unit == "version") {
		rows = Query(context, "SELECT snapshot_id FROM {METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id = " +
		                          std::to_string(GetInt(value)) + visible);
	} else {
		// a value without a time zone is a time of the client's time zone
		std::string time;
		auto type = value.GetLogicalType().GetTypeId();
		if (type == LogicalTypeId::TIMESTAMP_TZ || type == LogicalTypeId::VARCHAR) {
			time = SQLString(value.ToText()) + "::TIMESTAMPTZ";
		} else {
			// without ICU there is no TimeZone setting, and times are UTC
			auto time_zone = context.GetConfig().TryGetOption("TimeZone");
			if (time_zone && !time_zone->value.IsNull()) {
				time = "timezone(" + SQLString(time_zone->value.ToText()) + ", " + SQLString(value.ToText()) +
				       "::TIMESTAMP)";
			} else {
				time = SQLString(value.ToText()) + "::TIMESTAMP::TIMESTAMPTZ";
			}
		}
		auto future = Query(context, "SELECT " + time + " > now()");
		if (!future.empty() && !future[0][0].IsNull() && future[0][0].ToText() == "true") {
			throw InvalidInputException("Cannot time travel to a future timestamp: " + value.ToText());
		}
		rows = Query(context, "SELECT snapshot_id FROM {METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_time::TIMESTAMPTZ " +
		                          std::string(lower_bound ? ">" : "<") + "= " + time + visible +
		                          " ORDER BY snapshot_time::TIMESTAMPTZ " + (lower_bound ? "ASC" : "DESC") +
		                          " LIMIT 1");
	}
	if (rows.empty() || rows[0][0].IsNull()) {
		throw InvalidInputException("No snapshot found at " + unit + " " + value.ToText());
	}
	return GetInt(rows[0][0]);
}

static std::string SnapshotFilter(int64_t snapshot) {
	auto id = std::to_string(snapshot);
	return " " + id + " >= begin_snapshot AND (" + id + " < end_snapshot OR end_snapshot IS NULL) ";
}

//! Builds the columns of a table from its column rows, children after their
//! parents
static std::vector<DLColumn> BuildColumns(std::vector<std::pair<int64_t, DLColumn>> &rows, int64_t parent) {
	std::vector<DLColumn> result;
	for (auto &row : rows) {
		if (row.first == parent) {
			auto column = row.second;
			column.children = BuildColumns(rows, column.id);
			result.push_back(std::move(column));
		}
	}
	return result;
}

static DLColumn *FindColumnById(std::vector<DLColumn> &columns, int64_t id) {
	for (auto &column : columns) {
		if (column.id == id) {
			return &column;
		}
		if (auto child = FindColumnById(column.children, id)) {
			return child;
		}
	}
	return nullptr;
}

void DuckLakeTransaction::LoadCatalog(Context &context, DLCatalogState &state, int64_t at_snapshot) {
	state.snapshot = at_snapshot;
	auto filter = SnapshotFilter(at_snapshot);
	std::map<int64_t, std::shared_ptr<DLSchemaState>> schemas;
	for (auto &row : Query(context, "SELECT schema_id, schema_name, path, path_is_relative FROM "
	                                "{METADATA_CATALOG}.ducklake_schema WHERE" +
	                                    filter + "ORDER BY schema_id ASC")) {
		auto schema = std::make_shared<DLSchemaState>();
		schema->id = GetInt(row[0]);
		schema->name = GetText(row[1]);
		auto path = row[2].IsNull() ? schema->name + "/" : GetText(row[2]);
		schema->path =
		    DirectoryPath(ResolvePath(database.data_path, path, row[3].IsNull() || GetText(row[3]) == "true"));
		schemas[schema->id] = schema;
		state.schemas.push_back(schema);
	}
	std::map<int64_t, std::shared_ptr<DLTableState>> tables;
	for (auto &row : Query(context, "SELECT table_id, table_uuid::VARCHAR, schema_id, table_name, path, "
	                                "path_is_relative FROM {METADATA_CATALOG}.ducklake_table WHERE" +
	                                    filter + "ORDER BY table_id ASC")) {
		auto schema = schemas.find(GetInt(row[2]));
		if (schema == schemas.end()) {
			continue;
		}
		auto table = std::make_shared<DLTableState>();
		table->id = GetInt(row[0]);
		table->uuid = GetText(row[1]);
		table->schema = schema->second;
		table->name = GetText(row[3]);
		table->stored_path = row[4].IsNull() ? table->name + "/" : GetText(row[4]);
		bool relative = row[5].IsNull() || GetText(row[5]) == "true";
		table->path = DirectoryPath(ResolvePath(schema->second->path, table->stored_path, relative));
		table->snapshot = at_snapshot;
		tables[table->id] = table;
		state.tables.push_back(table);
	}
	std::map<int64_t, std::vector<std::pair<int64_t, DLColumn>>> column_rows;
	for (auto &row : Query(context, "SELECT table_id, column_id, column_name, column_type, "
	                                "initial_default, "
	                                "default_value, nulls_allowed, parent_column, default_value_type FROM "
	                                "{METADATA_CATALOG}.ducklake_column WHERE" +
	                                    filter + "ORDER BY table_id ASC, column_order ASC")) {
		DLColumn column;
		column.id = GetInt(row[1]);
		column.name = GetText(row[2]);
		column.type = GetText(row[3]);
		if (!row[4].IsNull()) {
			column.initial_default = GetText(row[4]);
		}
		if (!row[5].IsNull()) {
			column.default_value = GetText(row[5]);
		}
		if (!row[8].IsNull()) {
			column.default_value_type = GetText(row[8]);
			if (column.default_value_type != "literal" && column.default_value_type != "expression") {
				throw NotImplementedException("Column type " + column.default_value_type + " is not supported");
			}
		}
		column.nulls_allowed = row[6].IsNull() || GetText(row[6]) == "true";
		column_rows[GetInt(row[0])].emplace_back(GetInt(row[7], -1), std::move(column));
	}
	for (auto &row : Query(context, "SELECT table_id, max(column_id) FROM "
	                                "{METADATA_CATALOG}.ducklake_column "
	                                "GROUP BY table_id")) {
		auto table = tables.find(GetInt(row[0]));
		if (table != tables.end()) {
			table->second->next_column_id = GetInt(row[1], 0) + 1;
		}
	}
	for (auto &entry : column_rows) {
		auto table = tables.find(entry.first);
		if (table != tables.end()) {
			table->second->columns = BuildColumns(entry.second, -1);
		}
	}
	for (auto &row : Query(context, "SELECT part.partition_id, part.table_id, col.column_id, "
	                                "col.transform FROM "
	                                "{METADATA_CATALOG}.ducklake_partition_info part JOIN "
	                                "{METADATA_CATALOG}.ducklake_partition_column col USING "
	                                "(partition_id) WHERE" +
	                                    std::string(" ") + std::to_string(at_snapshot) +
	                                    " >= part.begin_snapshot AND (" + std::to_string(at_snapshot) +
	                                    " < part.end_snapshot OR part.end_snapshot IS NULL) "
	                                    "ORDER BY part.table_id, "
	                                    "part.partition_id, col.partition_key_index")) {
		auto table = tables.find(GetInt(row[1]));
		if (table == tables.end()) {
			continue;
		}
		table->second->partition_id = GetInt(row[0]);
		DLPartitionField field;
		field.column_id = GetInt(row[2]);
		field.transform = GetText(row[3]);
		table->second->partition.push_back(std::move(field));
	}
	for (auto &row : Query(context, "SELECT sort.sort_id, sort.table_id, expr.expression, "
	                                "expr.sort_direction, "
	                                "expr.null_order FROM "
	                                "{METADATA_CATALOG}.ducklake_sort_info sort JOIN "
	                                "{METADATA_CATALOG}.ducklake_sort_expression expr USING "
	                                "(sort_id) WHERE " +
	                                    std::to_string(at_snapshot) + " >= sort.begin_snapshot AND (" +
	                                    std::to_string(at_snapshot) +
	                                    " < sort.end_snapshot OR sort.end_snapshot IS NULL) "
	                                    "ORDER BY sort.table_id, "
	                                    "sort.sort_id, expr.sort_key_index")) {
		auto table = tables.find(GetInt(row[1]));
		if (table == tables.end()) {
			continue;
		}
		table->second->sort_id = GetInt(row[0]);
		DLSortField field;
		field.expression = GetText(row[2]);
		field.direction = Lower(GetText(row[3])) == "desc" ? "DESC" : "ASC";
		field.null_order = Lower(GetText(row[4])) == "nulls_first" ? "NULLS_FIRST" : "NULLS_LAST";
		table->second->sort.push_back(std::move(field));
	}
	std::vector<std::vector<Value>> view_rows;
	try {
		view_rows = Query(context, "SELECT view_id, view_uuid::VARCHAR, schema_id, "
		                           "view_name, sql, column_aliases "
		                           "FROM {METADATA_CATALOG}.ducklake_view WHERE" +
		                               filter + "ORDER BY view_id ASC");
	} catch (std::exception &ex) {
		throw InvalidInputException(std::string("Failed to get view information from DuckLake: ") + ex.what());
	}
	for (auto &row : view_rows) {
		auto schema = schemas.find(GetInt(row[2]));
		if (schema == schemas.end()) {
			continue;
		}
		auto view = std::make_shared<DLViewState>();
		view->id = GetInt(row[0]);
		view->uuid = GetText(row[1]);
		view->schema = schema->second;
		view->name = GetText(row[3]);
		view->sql = GetText(row[4]);
		auto aliases = GetText(row[5]);
		size_t start = 0;
		while (!aliases.empty() && start <= aliases.size()) {
			auto end = aliases.find(',', start);
			view->aliases.push_back(aliases.substr(start, end == std::string::npos ? std::string::npos : end - start));
			if (end == std::string::npos) {
				break;
			}
			start = end + 1;
		}
		state.views.push_back(view);
	}
	std::map<int64_t, std::shared_ptr<DLMacroState>> macros;
	for (auto &row : Query(context, "SELECT schema_id, macro_id, macro_name FROM "
	                                "{METADATA_CATALOG}.ducklake_macro "
	                                "WHERE" +
	                                    filter + "ORDER BY macro_id ASC")) {
		auto schema = schemas.find(GetInt(row[0]));
		if (schema == schemas.end()) {
			continue;
		}
		auto macro = std::make_shared<DLMacroState>();
		macro->id = GetInt(row[1]);
		macro->schema = schema->second;
		macro->name = GetText(row[2]);
		macros[macro->id] = macro;
	}
	if (!macros.empty()) {
		std::map<std::pair<int64_t, int64_t>, DLMacroImpl> impls;
		for (auto &row : Query(context, "SELECT macro_id, impl_id, sql, type FROM "
		                                "{METADATA_CATALOG}.ducklake_macro_impl "
		                                "ORDER BY macro_id ASC, impl_id ASC")) {
			if (macros.count(GetInt(row[0]))) {
				auto &impl = impls[{GetInt(row[0]), GetInt(row[1])}];
				impl.sql = GetText(row[2]);
				impl.type = GetText(row[3]);
			}
		}
		for (auto &row : Query(context, "SELECT macro_id, impl_id, parameter_name, "
		                                "parameter_type, default_value, "
		                                "default_value_type FROM "
		                                "{METADATA_CATALOG}.ducklake_macro_parameters "
		                                "ORDER BY macro_id ASC, impl_id ASC, column_id ASC")) {
			auto impl = impls.find({GetInt(row[0]), GetInt(row[1])});
			if (impl == impls.end()) {
				continue;
			}
			DLMacroParameter parameter;
			parameter.name = GetText(row[2]);
			parameter.type = row[3].IsNull() ? "unknown" : GetText(row[3]);
			parameter.default_value = row[4].IsNull() ? "NULL" : GetText(row[4]);
			parameter.default_value_type = row[5].IsNull() ? "unknown" : GetText(row[5]);
			impl->second.parameters.push_back(std::move(parameter));
		}
		for (auto &impl : impls) {
			macros[impl.first.first]->impls.push_back(std::move(impl.second));
		}
		for (auto &macro : macros) {
			if (!macro.second->impls.empty()) {
				state.macros.push_back(macro.second);
			}
		}
	}
	// comments are the tags named comment
	std::map<int64_t, std::optional<std::string> *> commented;
	for (auto &table : state.tables) {
		commented[table->id] = &table->comment;
	}
	for (auto &view : state.views) {
		commented[view->id] = &view->comment;
	}
	for (auto &row : Query(context, "SELECT object_id, value FROM "
	                                "{METADATA_CATALOG}.ducklake_tag WHERE" +
	                                    filter + "AND key = 'comment' ORDER BY object_id ASC")) {
		auto entry = commented.find(GetInt(row[0]));
		if (entry != commented.end() && !row[1].IsNull()) {
			*entry->second = GetText(row[1]);
		}
	}
	if (database.SupportsV1_1()) {
		std::map<int64_t, DLViewState *> views;
		for (auto &view : state.views) {
			views[view->id] = view.get();
		}
		for (auto &row : Query(context, "SELECT view_id, column_name, value FROM "
		                                "{METADATA_CATALOG}.ducklake_view_column_tag WHERE" +
		                                    filter + "AND key = 'comment' ORDER BY view_id ASC")) {
			auto view = views.find(GetInt(row[0]));
			if (view != views.end() && !row[2].IsNull()) {
				view->second->column_comments[GetText(row[1])] = GetText(row[2]);
			}
		}
	}
	for (auto &row : Query(context, "SELECT table_id, column_id, value FROM "
	                                "{METADATA_CATALOG}.ducklake_column_tag "
	                                "WHERE" +
	                                    filter + "AND key = 'comment' ORDER BY table_id ASC, column_id ASC")) {
		auto table = tables.find(GetInt(row[0]));
		if (table == tables.end() || row[2].IsNull()) {
			continue;
		}
		auto column = FindColumnById(table->second->columns, GetInt(row[1]));
		if (column) {
			column->comment = GetText(row[2]);
		}
	}
}

DLCatalogState &DuckLakeTransaction::GetCatalog(Context &context) {
	if (!catalog) {
		catalog = std::make_unique<DLCatalogState>();
		LoadCatalog(context, *catalog, GetSnapshot(context).id);
	}
	return *catalog;
}

DLCatalogState &DuckLakeTransaction::GetCatalogAt(Context &context, int64_t at_snapshot) {
	if (at_snapshot == GetSnapshot(context).id) {
		return GetCatalog(context);
	}
	auto &entry = catalogs_at[at_snapshot];
	if (!entry) {
		entry = std::make_unique<DLCatalogState>();
		LoadCatalog(context, *entry, at_snapshot);
	}
	return *entry;
}

std::map<int64_t, std::vector<std::pair<std::vector<std::string>, int64_t>>>
DuckLakeTransaction::LoadNameMaps(Context &context, const std::set<int64_t> &mapping_ids) {
	std::string ids;
	for (auto id : mapping_ids) {
		ids += (ids.empty() ? "" : ", ") + std::to_string(id);
	}
	std::map<int64_t, std::vector<std::pair<std::vector<std::string>, int64_t>>> result;
	std::map<std::pair<int64_t, int64_t>, std::vector<std::string>> paths;
	for (auto &row : Query(context, "SELECT mapping_id, column_id, source_name, target_field_id, parent_column, "
	                                "is_partition FROM {METADATA_CATALOG}.ducklake_name_mapping WHERE mapping_id IN (" +
	                                    ids + ") ORDER BY mapping_id, column_id")) {
		auto mapping_id = GetInt(row[0]);
		std::vector<std::string> path;
		if (GetText(row[5]) == "true") {
			// read from a hive partition of the file path
			result[mapping_id].emplace_back(std::vector<std::string> {HIVE_NAME_MAP_MARKER, GetText(row[2])},
			                                GetInt(row[3]));
			continue;
		}
		if (!row[4].IsNull()) {
			auto parent = paths.find(std::make_pair(mapping_id, GetInt(row[4])));
			if (parent == paths.end()) {
				throw InvalidInputException("Parent column " + std::to_string(GetInt(row[4])) +
				                            " not found when converting name map");
			}
			path = parent->second;
		}
		path.push_back(GetText(row[2]));
		paths[std::make_pair(mapping_id, GetInt(row[1]))] = path;
		result[mapping_id].emplace_back(std::move(path), GetInt(row[3]));
	}
	return result;
}

//! A name map as text, whatever the order of its columns
std::string NameMapKey(std::vector<std::pair<std::vector<std::string>, int64_t>> name_map) {
	std::sort(name_map.begin(), name_map.end());
	std::string result;
	for (auto &entry : name_map) {
		for (auto &component : entry.first) {
			result += component + '\x1f';
		}
		result += std::to_string(entry.second) + '\x1e';
	}
	return result;
}

void DuckLakeTransaction::LoadFiles(Context &context, DLTableState &table) {
	if (table.files_loaded) {
		return;
	}
	auto filter = SnapshotFilter(table.snapshot);
	auto rows = Query(
	    context, "SELECT d.data_file_id, d.path, d.path_is_relative, "
	             "d.record_count, d.file_size_bytes, "
	             "d.footer_size, d.row_id_start, del.delete_file_id, del.path, "
	             "del.path_is_relative, "
	             "del.delete_count, d.partial_max, d.partition_id, d.begin_snapshot, d.mapping_id, d.file_format FROM "
	             "(SELECT * FROM "
	             "{METADATA_CATALOG}.ducklake_data_file WHERE table_id = " +
	                 std::to_string(table.id) + " AND" + filter +
	                 ") d LEFT JOIN (SELECT * FROM "
	                 "{METADATA_CATALOG}.ducklake_delete_file WHERE table_id = " +
	                 std::to_string(table.id) + " AND" + filter +
	                 ") del ON d.data_file_id = del.data_file_id ORDER BY "
	                 "d.file_order ASC NULLS LAST, "
	                 "d.data_file_id ASC");
	for (auto &row : rows) {
		if (!row[15].IsNull() && Lower(GetText(row[15])) != "parquet") {
			throw NotImplementedException("Unsupported data file format: " + GetText(row[15]));
		}
		DLFile file;
		file.id = GetInt(row[0]);
		file.path = ResolvePath(table.path, GetText(row[1]), row[2].IsNull() || GetText(row[2]) == "true");
		file.record_count = GetInt(row[3], 0);
		file.file_size = GetInt(row[4], 0);
		file.footer_size = GetInt(row[5], 0);
		file.row_id_start = GetInt(row[6], 0);
		file.has_row_id_start = !row[6].IsNull();
		file.begin_snapshot = GetInt(row[13], -1);
		file.mapping_id = GetInt(row[14], -1);
		if (!row[7].IsNull()) {
			file.delete_file_id = GetInt(row[7]);
			file.delete_path = ResolvePath(table.path, GetText(row[8]), row[9].IsNull() || GetText(row[9]) == "true");
			file.delete_count = GetInt(row[10], 0);
		}
		file.partial_max = GetInt(row[11], -1);
		file.partition_id = GetInt(row[12], -1);
		table.files.push_back(std::move(file));
	}
	if (!table.files.empty()) {
		std::map<int64_t, DLFile *> by_id;
		for (auto &file : table.files) {
			by_id[file.id] = &file;
		}
		std::string exactness = database.SupportsV1_1() ? "min_is_exact, max_is_exact" : "NULL, NULL";
		for (auto &row : Query(context, "SELECT data_file_id, column_id, min_value, max_value, "
		                                "null_count, "
		                                "contains_nan, " +
		                                    exactness +
		                                    " FROM "
		                                "{METADATA_CATALOG}.ducklake_file_column_stats WHERE "
		                                "table_id = " +
		                                    std::to_string(table.id))) {
			auto file = by_id.find(GetInt(row[0]));
			if (file == by_id.end()) {
				continue;
			}
			auto &stats = file->second->column_statistics[GetInt(row[1])];
			if (!row[2].IsNull()) {
				stats["min"] = GetText(row[2]);
			}
			if (!row[3].IsNull()) {
				stats["max"] = GetText(row[3]);
			}
			if (!row[4].IsNull()) {
				stats["null_count"] = GetText(row[4]);
			}
			if (!row[5].IsNull()) {
				stats["contains_nan"] = GetText(row[5]);
			}
			if (!row[6].IsNull()) {
				stats["min_is_exact"] = GetText(row[6]);
			}
			if (!row[7].IsNull()) {
				stats["max_is_exact"] = GetText(row[7]);
			}
		}
		std::set<int64_t> mapping_ids;
		for (auto &file : table.files) {
			if (file.mapping_id >= 0) {
				mapping_ids.insert(file.mapping_id);
			}
		}
		if (!mapping_ids.empty()) {
			auto mappings = LoadNameMaps(context, mapping_ids);
			for (auto &file : table.files) {
				if (file.mapping_id >= 0) {
					file.name_map = mappings[file.mapping_id];
				}
			}
		}
	}
	for (auto &row : Query(context, "SELECT schema_version, table_name FROM "
	                                "{METADATA_CATALOG}.ducklake_inlined_data_tables WHERE table_id = " +
	                                    std::to_string(table.id))) {
		table.inlined_tables[GetInt(row[0])] = GetText(row[1]);
	}
	table.files_loaded = true;
}

std::vector<DLFile> DuckLakeTransaction::GetFiles(Context &context, DLTableState &table) {
	std::lock_guard<std::mutex> guard(lock);
	LoadFiles(context, table);
	std::vector<DLFile> result = table.files;
	// the committed inlined rows come before the files the transaction wrote, as row ids go
	auto inlined = GetCommittedInlinedFiles(*this, context, table);
	result.insert(result.end(), inlined.begin(), inlined.end());
	result.insert(result.end(), table.new_files.begin(), table.new_files.end());
	std::vector<DLFile> live;
	for (auto &file : result) {
		auto entry = table.new_deletes.find(file.path);
		if (entry != table.new_deletes.end()) {
			if (entry->second.path.empty()) {
				continue;
			}
			file.delete_path = entry->second.path;
			file.delete_count = entry->second.delete_count;
		}
		live.push_back(std::move(file));
	}
	return live;
}

DuckLakeSchema &DuckLakeTransaction::GetSchemaEntry(const std::shared_ptr<DLSchemaState> &schema, int64_t at_snapshot) {
	auto &entry = schema_entries[schema.get()];
	if (!entry) {
		entry = std::make_unique<DuckLakeSchema>(database, schema, at_snapshot);
	}
	return *entry;
}

static bool HasColumnCommentChanges(const std::vector<DLColumn> &columns) {
	for (auto &column : columns) {
		if (column.comment_changed || HasColumnCommentChanges(column.children)) {
			return true;
		}
	}
	return false;
}

//! Ends the comment tag of an object and writes the new one
static void WriteCommentTag(std::string &sql, const std::string &snap, const std::string &object_id,
                            const std::optional<std::string> &comment) {
	sql += "UPDATE {METADATA_CATALOG}.ducklake_tag SET end_snapshot = " + snap + " WHERE object_id = " + object_id +
	       " AND key = 'comment' AND end_snapshot IS NULL;\n";
	if (comment) {
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_tag VALUES (" + object_id + ", " + snap +
		       ", NULL, 'comment', " + SQLString(*comment) + ");\n";
	}
}

static void WriteColumnCommentTags(std::string &sql, const std::string &snap, const std::string &table_id,
                                   const std::vector<DLColumn> &columns) {
	for (auto &column : columns) {
		if (column.comment_changed) {
			auto column_id = std::to_string(column.id);
			sql += "UPDATE {METADATA_CATALOG}.ducklake_column_tag SET end_snapshot = " + snap +
			       " WHERE table_id = " + table_id + " AND column_id = " + column_id +
			       " AND key = 'comment' AND end_snapshot IS NULL;\n";
			if (column.comment) {
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_column_tag VALUES (" + table_id + ", " + column_id +
				       ", " + snap + ", NULL, 'comment', " + SQLString(*column.comment) + ");\n";
			}
		}
		WriteColumnCommentTags(sql, snap, table_id, column.children);
	}
}

bool DuckLakeTransaction::HasChanges() const {
	if (!catalog) {
		return false;
	}
	for (auto &schema : catalog->schemas) {
		if (schema->created != schema->dropped) {
			return true;
		}
	}
	for (auto &table : catalog->tables) {
		if (table->created && table->dropped) {
			continue;
		}
		if (table->created || table->dropped || table->altered || table->comment_changed ||
		    HasColumnCommentChanges(table->columns) || !table->new_files.empty() || !table->new_deletes.empty() ||
		    !table->inlined_deletes.empty() || table->partition_changed || table->sort_changed || !table->pending_options.empty()) {
			return true;
		}
	}
	for (auto &view : catalog->views) {
		if (view->created != view->dropped || ((view->comment_changed || view->Renamed()) && !view->dropped)) {
			return true;
		}
	}
	for (auto &macro : catalog->macros) {
		if (macro->created != macro->dropped) {
			return true;
		}
	}
	return false;
}

static std::mt19937_64 &RetryRandom() {
	thread_local std::mt19937_64 engine {std::random_device {}()};
	return engine;
}

void DuckLakeTransaction::Commit(Context &context) {
	if (!conn) {
		return;
	}
	int64_t attempt = 0;
	double wait_ms = 0;
	double backoff = 1;
	auto has_changes = HasChanges();
	auto base_snapshot = snapshot.id;
	while (true) {
		try {
			if (has_changes) {
				WriteCommit(context);
			}
			conn->Execute("COMMIT").Drain();
			if (has_changes) {
				database.SetLastCommit(snapshot.id + 1);
			}
			if (catalog) {
				for (auto &table : catalog->tables) {
					RemoveObsoleteFiles(context, *table);
				}
			}
			break;
		} catch (std::exception &ex) {
			auto &config = context.GetConfig();
			auto max_retries = GetInt(config.GetOption("ducklake_max_retry_count").value, 10);
			if (attempt == 0) {
				wait_ms = std::stod(config.GetOption("ducklake_retry_wait_ms").value.ToText());
				backoff = std::stod(config.GetOption("ducklake_retry_backoff").value.ToText());
			}
			std::string message = ex.what();
			bool conflict =
			    message.find("onflict") != std::string::npos || message.find("Duplicate key") != std::string::npos;
			if (!conflict || attempt >= max_retries) {
				try {
					conn->Execute("ROLLBACK").Drain();
				} catch (...) {
				}
				conn.reset();
				RemoveAllUncommittedFiles(context);
				if (conflict && max_retries > 0) {
					auto *error = dynamic_cast<Exception *>(&ex);
					auto raw = error && !error->GetRawMessage().empty() ? error->GetRawMessage() : message;
					auto text = "Failed to commit DuckLake transaction.\nExceeded the maximum retry count of " +
					            std::to_string(max_retries) +
					            " set by the ducklake_max_retry_count setting.\n. Consider increasing the value with: "
					            "e.g., \"SET ducklake_max_retry_count = " +
					            std::to_string(max_retries * 10) + ";\"\n" + raw;
					throw Exception(error ? error->GetCode() : DUCKDB_V2_ERROR_DATABASE_TRANSACTION, text, text);
				}
				throw;
			}
			// another transaction committed first: append on top of its snapshot
			try {
				conn->Execute("ROLLBACK").Drain();
			} catch (...) {
			}
			conn.reset();
			// a random share of the wait keeps concurrent committers from retrying in lockstep
			static constexpr double MAX_WAIT_MS = 60000;
			std::uniform_real_distribution<double> share(0.5, 1.0);
			auto sleep_ms = std::min(wait_ms * std::pow(backoff, static_cast<double>(attempt)), MAX_WAIT_MS);
			sleep_ms = std::max(sleep_ms * share(RetryRandom()), 0.0);
			std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(sleep_ms * 1000)));
			attempt++;
			snapshot_loaded = false;
			GetSnapshot(context);
			{
				try {
					CheckForConflicts(context, base_snapshot);
				} catch (...) {
					try {
						conn->Execute("ROLLBACK").Drain();
					} catch (...) {
					}
					conn.reset();
					RemoveAllUncommittedFiles(context);
					throw;
				}
			}
		}
	}
	conn.reset();
}

std::optional<int64_t> DuckLakeDatabase::GetLastCommit() {
	std::lock_guard<std::mutex> guard(last_commit_lock);
	return last_commit;
}

void DuckLakeDatabase::SetLastCommit(int64_t snapshot_id) {
	std::lock_guard<std::mutex> guard(last_commit_lock);
	last_commit = std::max(last_commit.value_or(snapshot_id), snapshot_id);
}

namespace {

//! The entries of the changes_made of a snapshot, split at the commas outside
//! quotes
std::vector<std::pair<std::string, std::string>> ParseChanges(const std::string &text) {
	std::vector<std::pair<std::string, std::string>> result;
	std::string entry;
	bool quoted = false;
	auto flush = [&]() {
		auto colon = entry.find(':');
		if (colon != std::string::npos) {
			result.emplace_back(entry.substr(0, colon), entry.substr(colon + 1));
		}
		entry.clear();
	};
	for (auto c : text) {
		if (c == '"') {
			quoted = !quoted;
		}
		if (c == ',' && !quoted) {
			flush();
			continue;
		}
		entry += c;
	}
	flush();
	return result;
}

//! The names of a "schema"."name" key of the changes, lowered
std::vector<std::string> ParseKey(const std::string &key) {
	std::vector<std::string> result;
	std::string part;
	bool quoted = false;
	for (idx_t i = 0; i < key.size(); i++) {
		auto c = key[i];
		if (c == '"') {
			if (quoted && i + 1 < key.size() && key[i + 1] == '"') {
				part += '"';
				i++;
				continue;
			}
			quoted = !quoted;
			continue;
		}
		if (c == '.' && !quoted) {
			result.push_back(Lower(part));
			part.clear();
			continue;
		}
		part += c;
	}
	result.push_back(Lower(part));
	return result;
}

[[noreturn]] void ThrowConflict(const std::string &action, int64_t id, const std::string &conflict_action) {
	throw Exception(DUCKDB_V2_ERROR_DATABASE_TRANSACTION, "Transaction conflict - attempting to " + action +
	                                                          " with index \"" + std::to_string(id) +
	                                                          "\" - but another transaction has " + conflict_action);
}

} // namespace

void DuckLakeTransaction::CheckForConflicts(Context &context, int64_t base_snapshot) {
	if (!catalog) {
		return;
	}
	std::map<std::string, std::set<int64_t>> ids;
	std::map<std::string, std::vector<std::vector<std::string>>> keys;
	for (auto &row : Query(context, "SELECT changes_made FROM "
	                                "{METADATA_CATALOG}.ducklake_snapshot_changes WHERE "
	                                "snapshot_id > " +
	                                    std::to_string(base_snapshot))) {
		if (row[0].IsNull()) {
			continue;
		}
		for (auto &change : ParseChanges(GetText(row[0]))) {
			if (change.first.rfind("created_", 0) == 0) {
				keys[change.first].push_back(ParseKey(change.second));
			} else {
				try {
					ids[change.first].insert(std::stoll(change.second));
				} catch (std::exception &) {
				}
			}
		}
	}
	auto has = [&](const char *kind, int64_t id) {
		auto entry = ids.find(kind);
		return entry != ids.end() && entry->second.count(id) > 0;
	};
	auto check = [&](int64_t id, const char *kind, const std::string &action, const char *conflict_action) {
		if (has(kind, id)) {
			ThrowConflict(action, id, conflict_action);
		}
	};
	auto created_by_other = [&](const char *kind, const std::vector<std::string> &key) {
		auto entry = keys.find(kind);
		if (entry == keys.end()) {
			return false;
		}
		return std::find(entry->second.begin(), entry->second.end(), key) != entry->second.end();
	};
	for (auto &schema : catalog->schemas) {
		if (schema->dropped && !schema->created) {
			check(schema->id, "dropped_schema", "drop schema", "dropped it already");
			for (auto kind : {"created_table", "created_view"}) {
				auto entry = keys.find(kind);
				if (entry == keys.end()) {
					continue;
				}
				for (auto &key : entry->second) {
					if (!key.empty() && key[0] == Lower(schema->name)) {
						throw Exception(DUCKDB_V2_ERROR_DATABASE_TRANSACTION,
						                "Transaction conflict - attempting to drop schema with name " +
						                    SQLIdentifier(schema->name) +
						                    " - but another transaction has created an entry in this "
						                    "schema");
					}
				}
			}
		}
		if (schema->created && !schema->dropped && created_by_other("created_schema", {Lower(schema->name)})) {
			throw Exception(DUCKDB_V2_ERROR_DATABASE_TRANSACTION,
			                "Transaction conflict - attempting to create schema with name " +
			                    SQLIdentifier(schema->name) +
			                    " - but another transaction has created a schema with this name "
			                    "already");
		}
	}
	auto check_created = [&](const DLSchemaState &schema, const std::string &name, const char *entry_type) {
		if (!schema.created) {
			check(schema.id, "dropped_schema",
			      std::string("create ") + entry_type + " \"" + name + "\" in schema " + SQLIdentifier(schema.name),
			      "dropped this schema");
		}
		std::vector<std::string> key {Lower(schema.name), Lower(name)};
		for (auto kind : {"created_table", "created_view"}) {
			if (created_by_other(kind, key)) {
				throw Exception(DUCKDB_V2_ERROR_DATABASE_TRANSACTION,
				                std::string("Transaction conflict - attempting to create ") + entry_type + " \"" +
				                    name + "\" in schema " + SQLIdentifier(schema.name) + " - but this " +
				                    (std::string(kind) == "created_view" ? "view" : "table") +
				                    " has been created by another transaction already");
			}
		}
	};
	for (auto &table : catalog->tables) {
		if (table->created) {
			if (!table->dropped) {
				check_created(*table->schema, table->name, "table");
			}
			continue;
		}
		auto id = table->id;
		if (table->dropped) {
			check(id, "dropped_table", "drop table", "dropped it already");
			continue;
		}
		bool altered = table->altered || table->comment_changed || HasColumnCommentChanges(table->columns) ||
		               table->partition_changed || table->sort_changed || !table->pending_options.empty();
		if (!table->new_files.empty()) {
			check(id, "dropped_table", "insert into table", "dropped it");
			check(id, "altered_table", "insert into table", "altered it");
			check(id, "deleted_from_table", "insert into table", "deleted from it");
			check(id, "inlined_delete", "insert into table", "deleted from it");
		}
		if (!table->new_deletes.empty() || !table->inlined_deletes.empty()) {
			check(id, "dropped_table", "delete from table", "dropped it");
			check(id, "altered_table", "delete from table", "altered it");
			check(id, "inserted_into_table", "delete from table", "inserted into it");
			check(id, "inlined_insert", "delete from table", "inserted into it");
			check(id, "deleted_from_table", "delete from table", "deleted from it");
			check(id, "inlined_delete", "delete from table", "deleted from it");
			if (!flushed_tables.count(id)) {
				// a flush of this transaction keeps the rows it deletes inlined
				check(id, "flushed_inlined", "delete from table", "compacted it");
			}
			check(id, "compacted_table", "delete from table", "compacted it");
			check(id, "merge_adjacent", "delete from table", "compacted it");
		}
		if (altered) {
			check(id, "dropped_table", "alter table", "dropped it");
			check(id, "altered_table", "alter table", "altered it");
		}
	}
	for (auto &view : catalog->views) {
		if (view->created) {
			if (!view->dropped) {
				check_created(*view->schema, view->name, "view");
			}
			continue;
		}
		if (view->dropped) {
			check(view->id, "dropped_view", "drop view", "dropped it already");
		} else if (view->comment_changed || view->Renamed()) {
			check(view->id, "dropped_view", "alter view", "dropped it");
			check(view->id, "altered_view", "alter view", "altered it");
		}
		if (view->Renamed() && !view->dropped) {
			check_created(*view->schema, view->name, "view");
		}
	}
}

bool DuckLakeTransaction::IsAppendOnly() const {
	if (!catalog) {
		return true;
	}
	for (auto &schema : catalog->schemas) {
		if (schema->created || schema->dropped) {
			return false;
		}
	}
	for (auto &table : catalog->tables) {
		if (table->created || table->dropped || table->altered || table->comment_changed ||
		    HasColumnCommentChanges(table->columns) || !table->new_deletes.empty() ||
		    !table->inlined_deletes.empty() || table->partition_changed ||
		    table->sort_changed || !table->pending_options.empty()) {
			return false;
		}
	}
	for (auto &view : catalog->views) {
		if (view->created || view->dropped || view->comment_changed || view->Renamed()) {
			return false;
		}
	}
	for (auto &macro : catalog->macros) {
		if (macro->created || macro->dropped) {
			return false;
		}
	}
	return true;
}

void DuckLakeTransaction::RemoveUncommittedFiles(Context &context, DLTableState &table) {
	for (auto &file : table.new_files) {
		if (!file.inlined && !file.external) {
			RemoveWrittenFile(context, file.path);
		}
	}
	for (auto &entry : table.new_deletes) {
		RemoveWrittenFile(context, entry.second.path);
	}
	RemoveObsoleteFiles(context, table);
}

void DuckLakeTransaction::RemoveObsoleteFiles(Context &context, DLTableState &table) {
	for (auto &path : table.obsolete_files) {
		RemoveWrittenFile(context, path);
	}
	table.obsolete_files.clear();
}

void DuckLakeTransaction::RemoveAllUncommittedFiles(Context &context) {
	if (!catalog) {
		return;
	}
	for (auto &table : catalog->tables) {
		RemoveUncommittedFiles(context, *table);
	}
}

void DuckLakeTransaction::Rollback(Context &context) {
	RemoveAllUncommittedFiles(context);
	if (!conn) {
		return;
	}
	try {
		conn->Execute("ROLLBACK").Drain();
	} catch (...) {
	}
	conn.reset();
}

static std::string OptionalText(const std::optional<std::string> &text) {
	return text ? SQLString(*text) : "NULL";
}

//! The ducklake_column rows of the columns by column id: the values after the
//! snapshot range and table id
static void ColumnRows(const std::vector<DLColumn> &columns, int64_t parent, std::map<int64_t, std::string> &rows) {
	for (auto &column : columns) {
		// like the original, the order of a column is its id
		rows[column.id] =
		    std::to_string(column.id) + ", " + SQLString(column.name) + ", " + SQLString(column.type) + ", " +
		    OptionalText(column.initial_default) + ", " + OptionalText(column.default_value) + ", " +
		    (column.nulls_allowed ? "true" : "false") + ", " + (parent < 0 ? "NULL" : std::to_string(parent)) + ", " +
		    SQLString(column.default_value ? column.default_value_type : "literal") + ", 'duckdb'";
		ColumnRows(column.children, column.id, rows);
	}
}

static void InsertColumnRow(std::string &sql, int64_t table_id, int64_t snapshot_id, int64_t column_id,
                            const std::string &values) {
	sql += "INSERT INTO {METADATA_CATALOG}.ducklake_column (column_id, "
	       "begin_snapshot, end_snapshot, table_id, "
	       "column_order, column_name, column_type, initial_default, "
	       "default_value, nulls_allowed, parent_column, "
	       "default_value_type, default_value_dialect) VALUES (" +
	       std::to_string(column_id) + ", " + std::to_string(snapshot_id) + ", NULL, " + std::to_string(table_id) +
	       ", " + values + ");\n";
}

static void WriteColumns(std::string &sql, int64_t table_id, int64_t snapshot_id, const std::vector<DLColumn> &columns,
                         int64_t parent) {
	std::map<int64_t, std::string> rows;
	ColumnRows(columns, parent, rows);
	for (auto &row : rows) {
		InsertColumnRow(sql, table_id, snapshot_id, row.first, row.second);
	}
}

//! Ends the rows of the columns an alter changed or dropped, and adds those of
//! the columns it changed or added
//! The leaf column types of a table, by column id
static void LeafColumnTypes(const std::vector<DLColumn> &columns, std::map<int64_t, std::string> &result) {
	for (auto &column : columns) {
		if (column.children.empty()) {
			result[column.id] = column.type;
		}
		LeafColumnTypes(column.children, result);
	}
}

//! Clears the table bounds of the columns promoted from FLOAT to DOUBLE: a FLOAT bound does not read back exactly as
//! DOUBLE
static std::string PromotedFloatStatsSQL(const std::vector<DLColumn> &before, const std::vector<DLColumn> &after,
                                         const std::string &table_id) {
	std::map<int64_t, std::string> old_types;
	std::map<int64_t, std::string> new_types;
	LeafColumnTypes(before, old_types);
	LeafColumnTypes(after, new_types);
	std::string sql;
	for (auto &entry : new_types) {
		auto old_type = old_types.find(entry.first);
		if (entry.second == "float64" && old_type != old_types.end() && old_type->second == "float32") {
			sql += "UPDATE {METADATA_CATALOG}.ducklake_table_column_stats SET min_value = NULL, max_value = NULL "
			       "WHERE table_id = " +
			       table_id + " AND column_id = " + std::to_string(entry.first) + ";\n";
		}
	}
	return sql;
}

static void WriteChangedColumns(std::string &sql, int64_t table_id, int64_t snapshot_id,
                                const std::vector<DLColumn> &before, const std::vector<DLColumn> &after) {
	std::map<int64_t, std::string> old_rows;
	std::map<int64_t, std::string> new_rows;
	ColumnRows(before, -1, old_rows);
	ColumnRows(after, -1, new_rows);
	std::string ended;
	for (auto &row : old_rows) {
		auto entry = new_rows.find(row.first);
		if (entry == new_rows.end() || entry->second != row.second) {
			ended += (ended.empty() ? "" : ", ") + std::to_string(row.first);
		}
	}
	if (!ended.empty()) {
		sql += "UPDATE {METADATA_CATALOG}.ducklake_column SET end_snapshot = " + std::to_string(snapshot_id) +
		       " WHERE table_id = " + std::to_string(table_id) + " AND end_snapshot IS NULL AND column_id IN (" +
		       ended + ");\n";
	}
	for (auto &row : new_rows) {
		auto entry = old_rows.find(row.first);
		if (entry == old_rows.end() || entry->second != row.second) {
			InsertColumnRow(sql, table_id, snapshot_id, row.first, row.second);
		}
	}
}

//! Widens ducklake_table_column_stats by the files a commit adds, as the original does. The first rows of a table
//! create its rows; a column without one (added after the first rows) or with an unknown bound keeps it unknown.
static std::string TableColumnStatsSQL(const DLTableState &table, const std::string &table_id, bool first_rows,
                                       bool exactness, const std::set<int64_t> &skipped) {
	std::vector<std::map<int64_t, std::map<std::string, std::string>>> file_stats;
	std::vector<int64_t> record_counts;
	for (auto &file : table.new_files) {
		file_stats.push_back(file.inlined ? InlinedBufferStatistics(file.path)
		                                  : file.column_statistics);
		StripSkippedStats(file_stats.back(), skipped);
		record_counts.push_back(file.record_count);
	}
	std::string sql;
	for (auto &column : table.columns) {
		if (!column.children.empty()) {
			continue;
		}
		ColumnBound bound;
		for (idx_t i = 0; i < file_stats.size(); i++) {
			auto stats = file_stats[i].find(column.id);
			bound.AddFile(stats == file_stats[i].end() ? nullptr : &stats->second, record_counts[i]);
		}
		auto type = column.DuckDBType();
		bool bounded = bound.state == ColumnBound::State::BOUNDED && IsBoundedType(column.type);
		auto new_min =
		    bounded ? "(" + ColumnBound::BoundSQL("list_min", bound.mins, type) + ")" : "CAST(NULL AS " + type + ")";
		auto new_max =
		    bounded ? "(" + ColumnBound::BoundSQL("list_max", bound.maxes, type) + ")" : "CAST(NULL AS " + type + ")";
		auto new_null = !bound.null_known ? std::string("NULL") : bound.null_count > 0 ? "true" : "false";
		// as the original, only a FLOAT or DOUBLE column tells whether it holds NaN
		auto is_float = column.type == "float32" || column.type == "float64";
		auto new_nan = !is_float || !bound.nan_known ? std::string("NULL") : bound.has_nan ? "true" : "false";
		auto where = " WHERE table_id = " + table_id + " AND column_id = " + std::to_string(column.id) + ";\n";
		// whether the new bounds are attained exactly
		auto min_exact = bounded ? ColumnBound::ExactSQL(new_min, bound.mins, bound.min_exact, type) : "NULL";
		auto max_exact = bounded ? ColumnBound::ExactSQL(new_max, bound.maxes, bound.max_exact, type) : "NULL";
		if (first_rows) {
			sql += "DELETE FROM {METADATA_CATALOG}.ducklake_table_column_stats" + where;
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_table_column_stats (table_id, column_id, contains_null, "
			       "contains_nan, min_value, max_value" +
			       std::string(exactness ? ", min_is_exact, max_is_exact" : "") + ") VALUES (" + table_id + ", " +
			       std::to_string(column.id) + ", CAST(" + new_null + " AS BOOLEAN), CAST(" + new_nan +
			       " AS BOOLEAN), " + new_min + "::VARCHAR, " + new_max + "::VARCHAR" +
			       (exactness ? ", CAST(" + min_exact + " AS BOOLEAN), CAST(" + max_exact + " AS BOOLEAN)"
			                  : std::string()) +
			       ");\n";
			continue;
		}
		std::string set = "contains_null = CASE WHEN contains_null IS NULL OR CAST(" + new_null +
		                  " AS BOOLEAN) IS NULL THEN NULL ELSE contains_null OR CAST(" + new_null + " AS BOOLEAN) END";
		set += ", contains_nan = CASE WHEN contains_nan IS NULL OR CAST(" + new_nan +
		       " AS BOOLEAN) IS NULL THEN NULL ELSE contains_nan OR CAST(" + new_nan + " AS BOOLEAN) END";
		if (bound.state == ColumnBound::State::UNKNOWN || (!bounded && bound.state != ColumnBound::State::NO_VALUES)) {
			set += ", min_value = NULL, max_value = NULL";
		} else if (bounded) {
			auto known = "min_value IS NULL OR max_value IS NULL OR TRY_CAST(min_value AS " + type +
			             ") IS NULL OR TRY_CAST(max_value AS " + type + ") IS NULL OR " + new_min + " IS NULL OR " +
			             new_max + " IS NULL";
			if (exactness) {
				// the exactness of the bound that wins, of both when they tie; SET reads the old values
				auto old_min = "TRY_CAST(min_value AS " + type + ")";
				auto old_max = "TRY_CAST(max_value AS " + type + ")";
				set += ", min_is_exact = CASE WHEN " + known + " THEN NULL WHEN " + new_min + " < " + old_min +
				       " THEN " + min_exact + " WHEN " + new_min + " = " + old_min + " THEN min_is_exact AND " +
				       min_exact + " ELSE min_is_exact END";
				set += ", max_is_exact = CASE WHEN " + known + " THEN NULL WHEN " + new_max + " > " + old_max +
				       " THEN " + max_exact + " WHEN " + new_max + " = " + old_max + " THEN max_is_exact AND " +
				       max_exact + " ELSE max_is_exact END";
			}
			set += ", min_value = CASE WHEN " + known + " THEN NULL ELSE least(TRY_CAST(min_value AS " + type + "), " +
			       new_min + ")::VARCHAR END";
			set += ", max_value = CASE WHEN " + known + " THEN NULL ELSE greatest(TRY_CAST(max_value AS " + type +
			       "), " + new_max + ")::VARCHAR END";
		}
		sql += "UPDATE {METADATA_CATALOG}.ducklake_table_column_stats SET " + set + where;
	}
	return sql;
}

static std::string StatText(const std::map<std::string, std::string> &stats, const char *name, bool quote) {
	auto entry = stats.find(name);
	if (entry == stats.end()) {
		return "NULL";
	}
	return quote ? SQLString(entry->second) : entry->second;
}

// writes value_count (non NULL values) and null_count, both unknown unless both are known
static std::string ValueCountText(const std::map<std::string, std::string> &stats) {
	auto values = stats.find("num_values");
	auto nulls = stats.find("null_count");
	if (values == stats.end() || nulls == stats.end()) {
		return "NULL, NULL";
	}
	auto value_count = std::stoull(values->second);
	auto null_count = std::stoull(nulls->second);
	if (null_count > value_count) {
		return "NULL, NULL";
	}
	return std::to_string(value_count - null_count) + ", " + nulls->second;
}

//! Takes the files a commit ends because every row was deleted out of the table stats, as the original does: while
//! rows remain the column stats are dropped, since they may cover the dropped values; once none do, they are reset
static std::string DroppedFileStatsSQL(const std::string &table_id, int64_t rows, int64_t size) {
	auto where = " WHERE table_id = " + table_id;
	auto remaining = "(SELECT record_count FROM {METADATA_CATALOG}.ducklake_table_stats" + where + ")";
	auto live_size = "(SELECT coalesce(sum(file_size_bytes), 0) FROM {METADATA_CATALOG}.ducklake_data_file" + where +
	                 " AND end_snapshot IS NULL)";
	auto r = std::to_string(rows);
	auto z = std::to_string(size);
	return "UPDATE {METADATA_CATALOG}.ducklake_table_stats SET record_count = record_count - " + r +
	       ", file_size_bytes = CASE WHEN record_count IS NOT NULL AND record_count - " + r +
	       " <= 0 THEN 0 WHEN file_size_bytes >= " + z + " THEN file_size_bytes - " + z + " ELSE " + live_size +
	       " END" + where + ";\n" + "DELETE FROM {METADATA_CATALOG}.ducklake_table_column_stats" + where +
	       " AND coalesce(" + remaining + ", 1) > 0;\n" +
	       "UPDATE {METADATA_CATALOG}.ducklake_table_column_stats SET contains_null = NULL, contains_nan = NULL, "
	       "min_value = NULL, max_value = NULL, extra_stats = NULL" +
	       where + " AND " + remaining + " <= 0;\n";
}

void DuckLakeTransaction::WriteCommit(Context &context) {
	auto snapshot_id = snapshot.id + 1;
	auto next_catalog_id = snapshot.next_catalog_id;
	auto next_file_id = snapshot.next_file_id;
	int64_t next_mapping_id = -1;
	bool schema_changed = false;
	std::vector<std::string> changes;
	auto snap = std::to_string(snapshot_id);
	std::string sql;
	std::vector<int64_t> schema_version_tables;

	for (auto &schema : catalog->schemas) {
		if (schema->created && !schema->dropped) {
			schema->id = next_catalog_id++;
			schema_changed = true;
			changes.push_back("created_schema:" + SQLIdentifier(schema->name));
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_schema (schema_id, schema_uuid, begin_snapshot, end_snapshot, schema_name, path, path_is_relative) VALUES (" +
			       std::to_string(schema->id) + ", " +
			       SQLString(GenerateUUID()) + "::UUID, " + snap + ", NULL, " + SQLString(schema->name) + ", " +
			       SQLString(schema->name + "/") + ", true);\n";
		} else if (schema->dropped && !schema->created) {
			schema_changed = true;
			changes.push_back("dropped_schema:" + std::to_string(schema->id));
			sql += "UPDATE {METADATA_CATALOG}.ducklake_schema SET end_snapshot = " + snap +
			       " WHERE schema_id = " + std::to_string(schema->id) + " AND end_snapshot IS NULL;\n";
		}
	}
	for (auto &view : catalog->views) {
		if (view->created && !view->dropped) {
			view->id = next_catalog_id++;
			schema_changed = true;
			changes.push_back("created_view:" + SQLIdentifier(view->schema->name) + "." + SQLIdentifier(view->name));
			std::string aliases;
			for (idx_t i = 0; i < view->aliases.size(); i++) {
				aliases += (i == 0 ? "" : ",") + view->aliases[i];
			}
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_view VALUES (" + std::to_string(view->id) + ", " +
			       SQLString(view->uuid) + "::UUID, " + snap + ", NULL, " + std::to_string(view->schema->id) + ", " +
			       SQLString(view->name) + ", 'duckdb', " + SQLString(view->sql) + ", " +
			       (aliases.empty() ? "NULL" : SQLString(aliases)) + ");\n";
		} else if (view->dropped && !view->created) {
			schema_changed = true;
			changes.push_back("dropped_view:" + std::to_string(view->id));
			sql += "UPDATE {METADATA_CATALOG}.ducklake_view SET end_snapshot = " + snap +
			       " WHERE view_id = " + std::to_string(view->id) + " AND end_snapshot IS NULL;\n";
		} else if (!view->created && !view->dropped && view->Renamed()) {
			// like the original, a renamed view keeps its id and gets a new row
			schema_changed = true;
			changes.push_back("created_view:" + SQLIdentifier(view->schema->name) + "." + SQLIdentifier(view->name));
			std::string aliases;
			for (idx_t i = 0; i < view->aliases.size(); i++) {
				aliases += (i == 0 ? "" : ",") + view->aliases[i];
			}
			sql += "UPDATE {METADATA_CATALOG}.ducklake_view SET end_snapshot = " + snap +
			       " WHERE view_id = " + std::to_string(view->id) + " AND end_snapshot IS NULL;\n";
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_view VALUES (" + std::to_string(view->id) + ", " +
			       SQLString(view->uuid) + "::UUID, " + snap + ", NULL, " + std::to_string(view->schema->id) + ", " +
			       SQLString(view->name) + ", 'duckdb', " + SQLString(view->sql) + ", " +
			       (aliases.empty() ? "NULL" : SQLString(aliases)) + ");\n";
		}
		if (view->comment_changed && !view->dropped) {
			schema_changed = true;
			if (!view->created) {
				changes.push_back("altered_view:" + std::to_string(view->id));
			}
			if (view->view_comment_changed) {
				WriteCommentTag(sql, snap, std::to_string(view->id), view->comment);
			}
			for (auto &name : view->changed_column_comments) {
				auto view_id = std::to_string(view->id);
				sql += "UPDATE {METADATA_CATALOG}.ducklake_view_column_tag SET end_snapshot = " + snap +
				       " WHERE view_id = " + view_id + " AND column_name = " + SQLString(name) +
				       " AND key = 'comment' AND end_snapshot IS NULL;\n";
				auto &comment = view->column_comments[name];
				if (comment) {
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_view_column_tag VALUES (" + view_id + ", " +
					       SQLString(name) + ", " + snap + ", NULL, 'comment', " + SQLString(*comment) + ");\n";
				}
			}
		}
	}
	for (auto &table : catalog->tables) {
		if (table->created && table->dropped) {
			continue;
		}
		auto table_id = std::to_string(table->id);
		if (table->dropped) {
			schema_changed = true;
			changes.push_back("dropped_table:" + table_id);
			for (auto name : {"ducklake_table", "ducklake_column", "ducklake_data_file", "ducklake_delete_file",
			                  "ducklake_partition_info", "ducklake_sort_info"}) {
				sql += std::string("UPDATE {METADATA_CATALOG}.") + name + " SET end_snapshot = " + snap +
				       " WHERE table_id = " + table_id + " AND end_snapshot IS NULL;\n";
			}
			continue;
		}
		if (table->created || table->altered) {
			schema_changed = true;
			if (table->created) {
				table->id = next_catalog_id++;
				table_id = std::to_string(table->id);
				changes.push_back("created_table:" + SQLIdentifier(table->schema->name) + "." +
				                  SQLIdentifier(table->name));
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_table_stats VALUES (" + table_id + ", 0, 0, 0);\n";
			} else {
				changes.push_back("altered_table:" + table_id);
			}
			// like the original, only a rename gives the table a new row, and only
			// the columns changed new rows
			bool renamed = !table->created && table->committed_saved && table->name != table->committed_name;
			if (renamed) {
				sql += "UPDATE {METADATA_CATALOG}.ducklake_table SET end_snapshot = " + snap +
				       " WHERE table_id = " + table_id + " AND end_snapshot IS NULL;\n";
			}
			if (table->created || renamed) {
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_table VALUES (" + table_id + ", " +
				       SQLString(table->uuid) + "::UUID, " + snap + ", NULL, " + std::to_string(table->schema->id) +
				       ", " + SQLString(table->name) + ", " + SQLString(table->stored_path) + ", true);\n";
			}
			if (table->created) {
				WriteColumns(sql, table->id, snapshot_id, table->columns, -1);
			} else {
				WriteChangedColumns(sql, table->id, snapshot_id, table->committed_columns, table->columns);
				sql += PromotedFloatStatsSQL(table->committed_columns, table->columns, table_id);
			}
		}
		if (table->schema_version_changed) {
			schema_version_tables.push_back(table->id);
		}
		// the inlined data table the rows the transaction inlined go to: that of the table's schema version
		std::string inlined_target;
		bool has_inlined = false;
		for (auto &file : table->new_files) {
			has_inlined = has_inlined || file.inlined;
		}
		auto inlined_tables_sql = "SELECT table_name, schema_version FROM "
		                          "{METADATA_CATALOG}.ducklake_inlined_data_tables WHERE table_id = " +
		                          table_id + " ORDER BY schema_version DESC LIMIT 1";
		if (table->schema_version_changed && (table->created || table->altered)) {
			if (!table->created) {
				// like the original, a superseded inlined data table without rows is dropped
				auto latest = Query(context, inlined_tables_sql);
				if (!latest.empty()) {
					auto name = GetText(latest[0][0]);
					if (Query(context, "SELECT 1 FROM {METADATA_CATALOG}." + SQLIdentifier(name) + " LIMIT 1")
					        .empty()) {
						sql += "DELETE FROM {METADATA_CATALOG}.ducklake_inlined_data_tables WHERE table_id = " +
						       table_id + " AND schema_version = " + std::to_string(GetInt(latest[0][1])) +
						       ";\nDROP TABLE IF EXISTS {METADATA_CATALOG}." + SQLIdentifier(name) + ";\n";
					}
				}
			}
			if (has_inlined || GetInliningLimit(*this, context, table->name, table->columns, table->schema->id,
			                                    table->id, &table->pending_options, false) > 0) {
				sql += CreateInlinedTableSQL(*table, INLINED_SCHEMA_VERSION);
				inlined_target = "ducklake_inlined_data_" + table_id + "_" + INLINED_SCHEMA_VERSION;
			}
		} else if (has_inlined) {
			auto versions = Query(context, "SELECT max(schema_version) FROM "
			                               "{METADATA_CATALOG}.ducklake_schema_versions WHERE table_id = " +
			                                   table_id);
			int64_t version = versions.empty() ? -1 : GetInt(versions[0][0]);
			auto latest = Query(context, inlined_tables_sql);
			if (!latest.empty() && GetInt(latest[0][1]) >= version) {
				inlined_target = GetText(latest[0][0]);
			} else {
				if (version < 0) {
					version = snapshot.schema_version;
				}
				sql += CreateInlinedTableSQL(*table, std::to_string(version));
				inlined_target = InlinedTableName(table->id, version);
			}
		}
		if (table->partition_changed) {
			auto write_spec = [&](const std::vector<DLPartitionField> &spec, const std::string &end) {
				auto spec_id = next_catalog_id++;
				auto partition_id = std::to_string(spec_id);
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_partition_info VALUES (" + partition_id + ", " +
				       table_id + ", " + snap + ", " + end + ");\n";
				for (idx_t i = 0; i < spec.size(); i++) {
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_partition_column "
					       "VALUES (" +
					       partition_id + ", " + table_id + ", " + std::to_string(i) + ", " +
					       std::to_string(spec[i].column_id) + ", " + SQLString(spec[i].transform) + ");\n";
				}
				return spec_id;
			};
			auto &specs = table->partition_specs;
			table->partition_spec_ids.assign(specs.size(), -1);
			// like the original, files written before another change of the
			// transaction keep a spec of their own, which ends where it begins
			for (idx_t i = 0; i + 1 < specs.size(); i++) {
				if (!specs[i].empty()) {
					schema_changed = true;
					table->partition_spec_ids[i] = write_spec(specs[i], snap);
				}
			}
			table->partition_id = table->committed_partition_id;
			if (table->partition != table->committed_partition) {
				schema_changed = true;
				if (!table->created && !table->altered) {
					changes.push_back("altered_table:" + table_id);
				}
				if (!table->created) {
					sql += "UPDATE {METADATA_CATALOG}.ducklake_partition_info SET "
					       "end_snapshot = " +
					       snap + " WHERE table_id = " + table_id + " AND end_snapshot IS NULL;\n";
				}
				table->partition_id = -1;
				// a reset leaves a spec without keys, which files then do not reference
				if (!table->partition.empty() || !table->created) {
					auto spec_id = write_spec(table->partition, "NULL");
					if (!table->partition.empty()) {
						table->partition_id = spec_id;
					}
				}
			}
			if (!specs.empty()) {
				table->partition_spec_ids.back() = table->partition_id;
			}
		}
		if (table->sort_changed && table->sort != table->committed_sort) {
			schema_changed = true;
			if (!table->created && !table->altered && !table->partition_changed) {
				changes.push_back("altered_table:" + table_id);
			}
			if (!table->created) {
				sql += "UPDATE {METADATA_CATALOG}.ducklake_sort_info SET end_snapshot = " + snap +
				       " WHERE table_id = " + table_id + " AND end_snapshot IS NULL;\n";
			}
			table->sort_id = -1;
			if (!table->sort.empty()) {
				table->sort_id = next_catalog_id++;
				auto sort_id = std::to_string(table->sort_id);
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_sort_info VALUES (" + sort_id + ", " + table_id + ", " +
				       snap + ", NULL);\n";
				for (idx_t i = 0; i < table->sort.size(); i++) {
					auto &field = table->sort[i];
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_sort_expression "
					       "VALUES (" +
					       sort_id + ", " + table_id + ", " + std::to_string(i) + ", " + SQLString(field.expression) +
					       ", 'duckdb', " + SQLString(field.direction) + ", " + SQLString(field.null_order) + ");\n";
				}
			}
		}
		for (auto &option : table->pending_options) {
			auto match = "key = " + SQLString(option.first) + " AND scope = 'table' AND scope_id = " + table_id;
			sql += "DELETE FROM {METADATA_CATALOG}.ducklake_metadata WHERE " + match + ";\n";
			if (option.second) {
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_metadata VALUES (" + SQLString(option.first) + ", " +
				       SQLString(*option.second) + ", 'table', " + table_id + ");\n";
			}
		}
		if (table->comment_changed || HasColumnCommentChanges(table->columns)) {
			schema_changed = true;
			if (!table->created && !table->altered) {
				changes.push_back("altered_table:" + table_id);
			}
			if (table->comment_changed) {
				WriteCommentTag(sql, snap, table_id, table->comment);
			}
			WriteColumnCommentTags(sql, snap, table_id, table->columns);
		}
		if (!table->new_files.empty()) {
			bool has_files = false;
			for (auto &file : table->new_files) {
				has_files = has_files || !file.inlined;
			}
			if (has_files) {
				changes.push_back("inserted_into_table:" + table_id);
			}
			if (has_inlined) {
				changes.push_back("inlined_insert:" + table_id);
			}
			int64_t record_count = 0;
			int64_t file_size = 0;
			auto row_id_start = Query(context, "SELECT next_row_id FROM {METADATA_CATALOG}.ducklake_table_stats "
			                                   "WHERE table_id = " +
			                                       table_id);
			int64_t next_row_id = row_id_start.empty() ? 0 : GetInt(row_id_start[0][0], 0);
			auto skipped = GetSkippedStatsFields(context, *table);
			for (auto &file : table->new_files) {
				StripSkippedStats(file.column_statistics, skipped);
			}
			sql += TableColumnStatsSQL(*table, table_id, next_row_id == 0, database.SupportsV1_1(), skipped);
			// the name maps of added files: one the table has already is reused
			std::map<std::string, int64_t> name_maps;
			for (auto &file : table->new_files) {
				if (file.name_map.empty()) {
					continue;
				}
				if (name_maps.empty()) {
					std::set<int64_t> ids;
					for (auto &row : Query(context, "SELECT mapping_id FROM {METADATA_CATALOG}.ducklake_column_mapping "
					                                "WHERE table_id = " +
					                                    table_id)) {
						ids.insert(GetInt(row[0]));
					}
					if (!ids.empty()) {
						for (auto &entry : LoadNameMaps(context, ids)) {
							name_maps.emplace(NameMapKey(entry.second), entry.first);
						}
					}
					name_maps.emplace(std::string(), -1);
				}
				auto key = NameMapKey(file.name_map);
				auto existing = name_maps.find(key);
				if (existing != name_maps.end()) {
					file.mapping_id = existing->second;
					continue;
				}
				if (next_mapping_id < 0) {
					auto max_id =
					    Query(context, "SELECT max(mapping_id) FROM {METADATA_CATALOG}.ducklake_column_mapping");
					next_mapping_id = max_id.empty() || max_id[0][0].IsNull() ? 0 : GetInt(max_id[0][0]) + 1;
				}
				file.mapping_id = next_mapping_id++;
				name_maps.emplace(key, file.mapping_id);
				auto mapping = std::to_string(file.mapping_id);
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_column_mapping VALUES (" + mapping + ", " + table_id +
				       ", 'map_by_name');\n";
				std::map<std::vector<std::string>, idx_t> column_ids;
				for (idx_t i = 0; i < file.name_map.size(); i++) {
					auto &path = file.name_map[i].first;
					if (path.size() == 2 && path[0] == HIVE_NAME_MAP_MARKER) {
						sql += "INSERT INTO {METADATA_CATALOG}.ducklake_name_mapping VALUES (" + mapping + ", " +
						       std::to_string(i) + ", " + SQLString(path[1]) + ", " +
						       std::to_string(file.name_map[i].second) + ", NULL, true);\n";
						continue;
					}
					column_ids[path] = i;
					auto parent_path = path;
					parent_path.pop_back();
					auto parent = parent_path.empty() ? std::string("NULL") : std::to_string(column_ids[parent_path]);
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_name_mapping VALUES (" + mapping + ", " +
					       std::to_string(i) + ", " + SQLString(path.back()) + ", " +
					       std::to_string(file.name_map[i].second) + ", " + parent + ", false);\n";
				}
			}
			for (auto &file : table->new_files) {
				if (file.inlined) {
					file.row_id_start = next_row_id;
					next_row_id += file.record_count;
					record_count += file.record_count;
					std::string columns;
					for (auto &column : table->columns) {
						columns += ", " + SQLIdentifier(column.name);
					}
					auto values = BufferProjection(file, table->columns, false);
					auto row_id = std::to_string(file.row_id_start) + " + file_row_number";
					if (file.inlined_row_ids) {
						// an updated row keeps its row id
						row_id = "COALESCE(" + SQLIdentifier(ROW_ID_COLUMN) + ", " + row_id + ")";
					}
					sql += "INSERT INTO {METADATA_CATALOG}." + SQLIdentifier(inlined_target) +
					       " ({INLINED_ROW_ID}, {INLINED_BEGIN}, {INLINED_END}" + columns + ") SELECT " + row_id +
					       ", " + snap +
					       ", NULL, " + values + " FROM read_parquet(" + SQLString(file.path) +
					       ", file_row_number = true) ORDER BY file_row_number;\n";
					continue;
				}
				file.id = next_file_id++;
				file.row_id_start = next_row_id;
				next_row_id += file.record_count;
				record_count += file.record_count;
				file_size += file.file_size;
				auto relative = file.path.rfind(table->path, 0) == 0;
				auto stored = relative ? file.path.substr(table->path.size()) : file.path;
				// a retried commit assigns the spec of the transaction a new id again
				auto file_partition = file.partition_id;
				if (file_partition <= PENDING_PARTITION_ID) {
					auto spec = static_cast<idx_t>(PENDING_PARTITION_ID - file_partition);
					file_partition = spec < table->partition_spec_ids.size() ? table->partition_spec_ids[spec] : -1;
				}
				auto partition_id = file_partition < 0 ? std::string("NULL") : std::to_string(file_partition);
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_data_file "
				       "(data_file_id, table_id, begin_snapshot, "
				       "end_snapshot, file_order, path, path_is_relative, file_format, "
				       "record_count, "
				       "file_size_bytes, footer_size, row_id_start, partition_id, mapping_id" +
				       std::string(database.SupportsV1_1() ? ", row_group_count" : "") +
				       ") "
				       "VALUES (" +
				       std::to_string(file.id) + ", " + table_id + ", " + snap + ", NULL, NULL, " + SQLString(stored) +
				       ", " + (relative ? "true" : "false") + ", 'parquet', " + std::to_string(file.record_count) +
				       ", " + std::to_string(file.file_size) + ", " + std::to_string(file.footer_size) + ", " +
				       std::to_string(file.row_id_start) + ", " + partition_id + ", " +
				       (file.mapping_id < 0 ? std::string("NULL") : std::to_string(file.mapping_id)) +
				       (!database.SupportsV1_1()       ? std::string()
				        : file.row_group_count < 0 ? std::string(", NULL")
				                                   : ", " + std::to_string(file.row_group_count)) +
				       ");\n";
				if (file_partition >= 0) {
					for (idx_t i = 0; i < file.partition_values.size(); i++) {
						sql += "INSERT INTO "
						       "{METADATA_CATALOG}.ducklake_file_partition_value VALUES (" +
						       std::to_string(file.id) + ", " + table_id + ", " + std::to_string(i) + ", " +
						       OptionalText(file.partition_values[i]) + ");\n";
					}
				}
				for (auto &stats : file.column_statistics) {
					auto &values = stats.second;
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_file_column_stats "
					       "(data_file_id, table_id, column_id, column_size_bytes, value_count, null_count, min_value, max_value, contains_nan, extra_stats" +
					       std::string(database.SupportsV1_1() ? ", min_is_exact, max_is_exact" : "") +
					       ") VALUES (" +
					       std::to_string(file.id) + ", " + table_id + ", " + std::to_string(stats.first) + ", " +
					       StatText(values, "column_size_bytes", false) + ", " + ValueCountText(values) + ", " + StatText(values, "min", true) + ", " +
					       StatText(values, "max", true) + ", " + StatText(values, "contains_nan", false) + ", NULL" +
					       (database.SupportsV1_1() ? ", " + StatText(values, "min_is_exact", false) + ", " +
					                                      StatText(values, "max_is_exact", false)
					                                : std::string()) +
					       ");\n";
				}
			}
			sql += "UPDATE {METADATA_CATALOG}.ducklake_table_stats SET record_count "
			       "= record_count + " +
			       std::to_string(record_count) + ", next_row_id = " + std::to_string(next_row_id) +
			       ", file_size_bytes = file_size_bytes + " + std::to_string(file_size) +
			       " WHERE table_id = " + table_id + ";\n";
		}
		if (!table->new_deletes.empty()) {
			changes.push_back("deleted_from_table:" + table_id);
			std::map<std::string, const DLFile *> files;
			for (auto &file : table->files) {
				files[file.path] = &file;
			}
			for (auto &file : table->new_files) {
				files[file.path] = &file;
			}
			int64_t dropped_rows = 0;
			int64_t dropped_size = 0;
			for (auto &entry : table->new_deletes) {
				auto file = files.find(entry.first);
				if (file == files.end()) {
					throw InvalidInputException("DuckLake delete of an unknown file " + entry.first);
				}
				if (file->second->delete_file_id >= 0) {
					sql += "UPDATE {METADATA_CATALOG}.ducklake_delete_file SET "
					       "end_snapshot = " +
					       snap + " WHERE delete_file_id = " + std::to_string(file->second->delete_file_id) + ";\n";
				}
				auto &delete_file = entry.second;
				if (delete_file.path.empty()) {
					sql += "UPDATE {METADATA_CATALOG}.ducklake_data_file SET "
					       "end_snapshot = " +
					       snap + " WHERE data_file_id = " + std::to_string(file->second->id) + ";\n";
					dropped_rows += file->second->record_count;
					dropped_size += file->second->file_size;
					continue;
				}
				auto relative = delete_file.path.rfind(table->path, 0) == 0;
				auto stored = relative ? delete_file.path.substr(table->path.size()) : delete_file.path;
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_delete_file "
				       "(delete_file_id, table_id, "
				       "begin_snapshot, end_snapshot, data_file_id, path, "
				       "path_is_relative, format, delete_count, "
				       "file_size_bytes, footer_size" +
				       std::string(database.SupportsV1_1() ? ", row_group_count" : "") + ") VALUES (" +
				       std::to_string(next_file_id++) + ", " + table_id + ", " + snap + ", NULL, " +
				       std::to_string(file->second->id) + ", " + SQLString(stored) + ", " +
				       (relative ? "true" : "false") + ", 'parquet', " + std::to_string(delete_file.delete_count) +
				       ", " + std::to_string(delete_file.file_size) + ", " + std::to_string(delete_file.footer_size) +
				       (!database.SupportsV1_1()             ? std::string()
				        : delete_file.row_group_count < 0 ? std::string(", NULL")
				                                          : ", " + std::to_string(delete_file.row_group_count)) +
				       ");\n";
			}
			if (dropped_rows > 0 || dropped_size > 0) {
				sql += DroppedFileStatsSQL(table_id, dropped_rows, dropped_size);
			}
		}
	}
	for (auto &table : catalog->tables) {
		if (table->dropped || table->inlined_deletes.empty()) {
			continue;
		}
		bool any = false;
		for (auto &entry : table->inlined_deletes) {
			if (entry.second.empty()) {
				continue;
			}
			any = true;
			std::string ids;
			for (auto id : entry.second) {
				ids += (ids.empty() ? "" : ", ") + std::to_string(id);
			}
			sql += "UPDATE {METADATA_CATALOG}." + SQLIdentifier(entry.first) + " SET {INLINED_END} = " + snap +
			       " WHERE {INLINED_END} IS NULL AND {INLINED_BEGIN} < " + snap + " AND {INLINED_ROW_ID} IN (" + ids +
			       ");\n";
		}
		if (any) {
			changes.push_back("inlined_delete:" + std::to_string(table->id));
		}
	}
	for (auto table_macros : {false, true}) {
		auto kind = std::string(table_macros ? "table_macro" : "scalar_macro");
		for (auto &macro : catalog->macros) {
			if (macro->IsTableMacro() != table_macros || macro->created == macro->dropped) {
				continue;
			}
			schema_changed = true;
			if (macro->dropped) {
				changes.push_back("dropped_" + kind + ":" + std::to_string(macro->id));
				sql += "UPDATE {METADATA_CATALOG}.ducklake_macro SET end_snapshot = " + snap +
				       " WHERE macro_id = " + std::to_string(macro->id) + " AND end_snapshot IS NULL;\n";
				continue;
			}
			macro->id = next_catalog_id++;
			auto macro_id = std::to_string(macro->id);
			changes.push_back("created_" + kind + ":" + macro->schema->name + "." + SQLIdentifier(macro->name));
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_macro VALUES (" + std::to_string(macro->schema->id) + ", " +
			       macro_id + ", " + SQLString(macro->name) + ", " + snap + ", NULL);\n";
			for (idx_t i = 0; i < macro->impls.size(); i++) {
				auto &impl = macro->impls[i];
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_macro_impl VALUES (" + macro_id + ", " +
				       std::to_string(i) + ", 'duckdb', " + SQLString(impl.sql) + ", " + SQLString(impl.type) + ");\n";
				for (idx_t p = 0; p < impl.parameters.size(); p++) {
					auto &parameter = impl.parameters[p];
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_macro_parameters "
					       "VALUES (" +
					       macro_id + ", " + std::to_string(i) + ", " + std::to_string(p) + ", " +
					       SQLString(parameter.name) + ", " + SQLString(parameter.type) + ", " +
					       SQLString(parameter.default_value) + ", " + SQLString(parameter.default_value_type) + ");\n";
				}
			}
		}
	}
	auto schema_version = snapshot.schema_version + (schema_changed ? 1 : 0);
	sql += "INSERT INTO {METADATA_CATALOG}.ducklake_snapshot VALUES (" + snap + ", NOW(), " +
	       std::to_string(schema_version) + ", " + std::to_string(next_catalog_id) + ", " +
	       std::to_string(next_file_id) + ");\n";
	std::string changes_made;
	for (idx_t i = 0; i < changes.size(); i++) {
		changes_made += (i == 0 ? "" : ",") + changes[i];
	}
	if (!commit_info_set) {
		auto required = Query(context, "SELECT value FROM {METADATA_CATALOG}.ducklake_metadata WHERE key = "
		                               "'require_commit_message' AND scope IS NULL");
		if (!required.empty() && Lower(GetText(required[0][0])) == "true") {
			throw Exception(DUCKDB_V2_ERROR_CONFIGURATION_INVALID,
			                "Commit Information for the snapshot is required but has not been provided. \n * Provide "
			                "the information with \"CALL ducklake.set_commit_message('author_name', 'commit_message'); "
			                "\n * Set the required commit message to false with \"CALL "
			                "ducklake.set_option('require_commit_message', False)\" '\"");
		}
	}
	sql += "INSERT INTO {METADATA_CATALOG}.ducklake_snapshot_changes VALUES (" + snap + ", " + SQLString(changes_made) +
	       ", " + OptionalText(commit_author) + ", " + OptionalText(commit_message) + ", " +
	       OptionalText(commit_extra_info) + ");\n";
	if (schema_changed) {
		// the schema version of every table whose columns or partitioning changed
		for (auto table_id : schema_version_tables) {
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_schema_versions VALUES (" + snap + ", " +
			       std::to_string(schema_version) + ", " + std::to_string(table_id) + ");\n";
		}
	}
	sql = ReplaceText(sql, INLINED_SCHEMA_VERSION, std::to_string(schema_version));
	ExecuteAll(*conn, database.Format(sql));
}

//===--------------------------------------------------------------------===//
// The database
//===--------------------------------------------------------------------===//
DuckLakeDatabase::DuckLakeDatabase(VirtualCatalog::AttachInput &input)
    : VirtualDatabase(input), name(input.GetName()),
      scan_function(*this, MakeScanFunction(input.GetContext().GetFactory())) {
	auto &context = input.GetContext();
	auto conn = context.Connect();
	Initialize(conn, input);
}

static std::optional<std::string> GetTextOption(VirtualCatalog::AttachInput &input, const char *name) {
	auto value = input.GetOption(name);
	if (!value || value->IsNull()) {
		return std::nullopt;
	}
	return value->ToText();
}

//===--------------------------------------------------------------------===//
// Migration of older metadata, as the original migrates it
//===--------------------------------------------------------------------===//
namespace {

const char *const MIGRATE_V01 = R"(
ALTER TABLE {METADATA_CATALOG}.ducklake_schema ADD COLUMN path VARCHAR DEFAULT '';
ALTER TABLE {METADATA_CATALOG}.ducklake_schema ADD COLUMN path_is_relative BOOLEAN DEFAULT TRUE;
ALTER TABLE {METADATA_CATALOG}.ducklake_table ADD COLUMN path VARCHAR DEFAULT '';
ALTER TABLE {METADATA_CATALOG}.ducklake_table ADD COLUMN path_is_relative BOOLEAN DEFAULT TRUE;
ALTER TABLE {METADATA_CATALOG}.ducklake_metadata ADD COLUMN scope VARCHAR;
ALTER TABLE {METADATA_CATALOG}.ducklake_metadata ADD COLUMN scope_id BIGINT;
ALTER TABLE {METADATA_CATALOG}.ducklake_data_file ADD COLUMN mapping_id BIGINT;
CREATE TABLE {METADATA_CATALOG}.ducklake_column_mapping(mapping_id BIGINT, table_id BIGINT, type VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_name_mapping(mapping_id BIGINT, column_id BIGINT, source_name VARCHAR, target_field_id BIGINT, parent_column BIGINT);
UPDATE {METADATA_CATALOG}.ducklake_partition_column SET column_id = (SELECT LIST(column_id ORDER BY column_order) FROM {METADATA_CATALOG}.ducklake_column WHERE table_id = ducklake_partition_column.table_id AND parent_column IS NULL AND end_snapshot IS NULL)[ducklake_partition_column.column_id + 1];
UPDATE {METADATA_CATALOG}.ducklake_metadata SET value = '0.2' WHERE key = 'version';
)";

const char *const MIGRATE_V02 = R"(
ALTER TABLE {METADATA_CATALOG}.ducklake_name_mapping ADD COLUMN {IF_NOT_EXISTS} is_partition BOOLEAN DEFAULT false;
ALTER TABLE {METADATA_CATALOG}.ducklake_snapshot_changes ADD COLUMN {IF_NOT_EXISTS} author VARCHAR DEFAULT NULL;
ALTER TABLE {METADATA_CATALOG}.ducklake_snapshot_changes ADD COLUMN {IF_NOT_EXISTS} commit_message VARCHAR DEFAULT NULL;
ALTER TABLE {METADATA_CATALOG}.ducklake_snapshot_changes ADD COLUMN {IF_NOT_EXISTS} commit_extra_info VARCHAR DEFAULT NULL;
UPDATE {METADATA_CATALOG}.ducklake_metadata SET value = '0.3' WHERE key = 'version';
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_schema_versions(begin_snapshot BIGINT, schema_version BIGINT);
INSERT INTO {METADATA_CATALOG}.ducklake_schema_versions SELECT * FROM (SELECT MIN(snapshot_id), schema_version FROM {METADATA_CATALOG}.ducklake_snapshot GROUP BY schema_version ORDER BY schema_version) t {WHERE_EMPTY};
ALTER TABLE {IF_EXISTS} {METADATA_CATALOG}.ducklake_file_column_statistics RENAME TO ducklake_file_column_stats;
ALTER TABLE {METADATA_CATALOG}.ducklake_file_column_stats ADD COLUMN {IF_NOT_EXISTS} extra_stats VARCHAR DEFAULT NULL;
ALTER TABLE {METADATA_CATALOG}.ducklake_table_column_stats ADD COLUMN {IF_NOT_EXISTS} extra_stats VARCHAR DEFAULT NULL;
)";

const char *const MIGRATE_V03 = R"(
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_macro(schema_id BIGINT, macro_id BIGINT, macro_name VARCHAR, begin_snapshot BIGINT, end_snapshot BIGINT);
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_macro_impl(macro_id BIGINT, impl_id BIGINT, dialect VARCHAR, sql VARCHAR, type VARCHAR);
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_macro_parameters(macro_id BIGINT, impl_id BIGINT,column_id BIGINT, parameter_name VARCHAR, parameter_type VARCHAR, default_value VARCHAR, default_value_type VARCHAR);
ALTER TABLE {METADATA_CATALOG}.ducklake_column ADD COLUMN {IF_NOT_EXISTS} default_value_type VARCHAR DEFAULT 'literal';
UPDATE {METADATA_CATALOG}.ducklake_column SET default_value_type = 'literal' WHERE default_value_type IS NULL;
ALTER TABLE {METADATA_CATALOG}.ducklake_column ADD COLUMN {IF_NOT_EXISTS} default_value_dialect VARCHAR DEFAULT NULL;
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_sort_info(sort_id BIGINT, table_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT);
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_sort_expression(sort_id BIGINT, table_id BIGINT, sort_key_index BIGINT, expression VARCHAR, dialect VARCHAR, sort_direction VARCHAR, null_order VARCHAR);
CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_file_variant_stats(data_file_id BIGINT, table_id BIGINT, column_id BIGINT, variant_path VARCHAR, shredded_type VARCHAR, column_size_bytes BIGINT, value_count BIGINT, null_count BIGINT, min_value VARCHAR, max_value VARCHAR, contains_nan BOOLEAN, extra_stats VARCHAR);
ALTER TABLE {METADATA_CATALOG}.ducklake_schema_versions ADD COLUMN {IF_NOT_EXISTS} table_id BIGINT;
ALTER TABLE {METADATA_CATALOG}.ducklake_data_file ADD COLUMN {IF_NOT_EXISTS} partial_max BIGINT;
ALTER TABLE {METADATA_CATALOG}.ducklake_delete_file ADD COLUMN {IF_NOT_EXISTS} partial_max BIGINT;
CREATE TEMP TABLE {IF_NOT_EXISTS} __ducklake_partial_max_migration AS
SELECT data_file_id, TRY_CAST(regexp_extract(partial_file_info, 'partial_max:(\d+)', 1) AS BIGINT) AS partial_max
FROM {METADATA_CATALOG}.ducklake_data_file
WHERE partial_file_info IS NOT NULL AND partial_file_info LIKE '%partial_max:%';
ALTER TABLE {METADATA_CATALOG}.ducklake_data_file DROP COLUMN {IF_EXISTS} partial_file_info;
UPDATE {METADATA_CATALOG}.ducklake_data_file AS df
SET partial_max = m.partial_max
FROM __ducklake_partial_max_migration m
WHERE df.data_file_id = m.data_file_id;
DROP TABLE IF EXISTS __ducklake_partial_max_migration;
UPDATE {METADATA_CATALOG}.ducklake_metadata SET value = '0.4' WHERE key = 'version';
)";

const char *const MIGRATE_V03_SCHEMA_VERSIONS = R"(
INSERT INTO {METADATA_CATALOG}.ducklake_schema_versions (table_id, begin_snapshot, schema_version)
SELECT t.table_id, sv.begin_snapshot, sv.schema_version
FROM {METADATA_CATALOG}.ducklake_schema_versions sv
JOIN {METADATA_CATALOG}.ducklake_table t
  ON sv.begin_snapshot BETWEEN t.begin_snapshot
                           AND COALESCE(t.end_snapshot, sv.begin_snapshot)
WHERE sv.table_id IS NULL;
DELETE FROM {METADATA_CATALOG}.ducklake_schema_versions WHERE table_id IS NULL;
)";

std::string MigrationSQL(std::string sql, bool allow_failures) {
	auto replace = [&](const std::string &key, const std::string &value) {
		sql = ReplaceText(sql, key, value);
	};
	replace("{IF_NOT_EXISTS}", allow_failures ? "IF NOT EXISTS" : "");
	replace("{IF_EXISTS}", allow_failures ? "IF EXISTS" : "");
	replace("{WHERE_EMPTY}", allow_failures ? "WHERE NOT EXISTS (SELECT 1 FROM "
	                                          "{METADATA_CATALOG}.ducklake_schema_versions)"
	                                        : "");
	return sql;
}

} // namespace

bool IsMigratableVersion(const std::string &version) {
	return version == "0.1" || version == "0.2" || version == "0.3-dev1" || version == "0.3" || version == "0.4-dev1" ||
	       version == "0.4";
}

//! The order of the DuckLake versions; -1 for an unknown one
static int VersionRank(const std::string &version) {
	static const char *const VERSIONS[] = {"0.1", "0.2", "0.3-dev1", "0.3", "0.4-dev1", "0.4", "1.0", "1.1-dev1", "1.1"};
	for (int i = 0; i < 9; i++) {
		if (version == VERSIONS[i]) {
			return i;
		}
	}
	return -1;
}

//! A version a DuckLake can be written in, as an option names it
static std::string WritableVersion(const std::string &version, const std::string &option_name) {
	auto rank = VersionRank(version);
	if (rank < 0) {
		throw InvalidInputException("Unsupported ducklake_version '" + version + "'");
	}
	if (version != DUCKLAKE_VERSION_1_0 && version != DUCKLAKE_VERSION) {
		throw InvalidInputException(option_name + " must be '1.0' or '1.1', got '" + version + "'");
	}
	return version;
}

const char *const V1_1_ADDED_COLUMNS[][3] = {{"ducklake_data_file", "row_group_count", "BIGINT"},
                                             {"ducklake_delete_file", "row_group_count", "BIGINT"},
                                             {"ducklake_file_column_stats", "min_is_exact", "BOOLEAN DEFAULT NULL"},
                                             {"ducklake_file_column_stats", "max_is_exact", "BOOLEAN DEFAULT NULL"},
                                             {"ducklake_table_column_stats", "min_is_exact", "BOOLEAN DEFAULT NULL"},
                                             {"ducklake_table_column_stats", "max_is_exact", "BOOLEAN DEFAULT NULL"},
                                             {"ducklake_schema", "parent_schema_id", "BIGINT"}};

const char *const V1_1_VIEW_COLUMN_TAG =
    "CREATE TABLE {IF_NOT_EXISTS} {METADATA_CATALOG}.ducklake_view_column_tag(view_id BIGINT, column_name VARCHAR, "
    "begin_snapshot BIGINT, end_snapshot BIGINT, key VARCHAR, value VARCHAR);\n";

const char *const MIGRATE_INLINED_SCHEMA_VERSIONS = R"(
INSERT INTO {METADATA_CATALOG}.ducklake_schema_versions (begin_snapshot, schema_version, table_id)
SELECT DISTINCT commits.snapshot_id, idt.schema_version, idt.table_id
FROM (
	SELECT snapshot_id, schema_version, LAG(snapshot_id) OVER (ORDER BY snapshot_id) AS previous_snapshot_id,
		LAG(schema_version) OVER (ORDER BY snapshot_id) AS previous_schema_version
	FROM {METADATA_CATALOG}.ducklake_snapshot
) commits
JOIN {METADATA_CATALOG}.ducklake_inlined_data_tables idt
	ON idt.schema_version > commits.previous_schema_version AND idt.schema_version <= commits.schema_version
WHERE commits.previous_snapshot_id = commits.snapshot_id - 1
AND commits.previous_schema_version < commits.schema_version
AND NOT EXISTS (
	SELECT 1 FROM {METADATA_CATALOG}.ducklake_schema_versions sv
	WHERE sv.table_id = idt.table_id AND sv.schema_version = idt.schema_version
) AND (
	SELECT COUNT(*) FROM {METADATA_CATALOG}.ducklake_schema_versions sv
	WHERE sv.table_id = idt.table_id AND sv.begin_snapshot <= commits.snapshot_id
) > 1;
)";

const char *const MIGRATE_RENAMED_FIELD_DEFAULTS = R"(
UPDATE {METADATA_CATALOG}.ducklake_column AS renamed
SET initial_default = original.initial_default, default_value = original.default_value,
	default_value_type = original.default_value_type, default_value_dialect = original.default_value_dialect
FROM {METADATA_CATALOG}.ducklake_column AS original
WHERE renamed.parent_column IS NOT NULL AND renamed.initial_default IS NULL
AND original.table_id = renamed.table_id AND original.column_id = renamed.column_id
AND original.initial_default IS NOT NULL AND original.begin_snapshot < renamed.begin_snapshot
AND NOT EXISTS (
	SELECT 1 FROM {METADATA_CATALOG}.ducklake_column later
	WHERE later.table_id = original.table_id AND later.column_id = original.column_id
	AND later.initial_default IS NOT NULL AND later.begin_snapshot > original.begin_snapshot
	AND later.begin_snapshot < renamed.begin_snapshot
);
)";

void DuckLakeDatabase::MigrateInlinedColumnNames(Connection &conn) {
	auto tables = FetchAll(conn.Execute(Format(
	    "SELECT idt.table_name, tbl.table_name FROM {METADATA_CATALOG}.ducklake_inlined_data_tables idt LEFT JOIN "
	    "{METADATA_CATALOG}.ducklake_table tbl ON idt.table_id = tbl.table_id AND tbl.end_snapshot IS NULL")));
	static const char *const OLD_NAMES[] = {"row_id", "begin_snapshot", "end_snapshot"};
	static const char *const NEW_NAMES[] = {"_ducklake_row_id", "_ducklake_begin_snapshot", "_ducklake_end_snapshot"};
	std::string query;
	for (auto &row : tables) {
		auto table_name = GetText(row[0]);
		auto user_table_name = row[1].IsNull() ? table_name : GetText(row[1]);
		std::vector<std::string> names;
		try {
			auto probe = conn.Execute(Format("SELECT * FROM {METADATA_CATALOG}." + SQLIdentifier(table_name) +
			                                 " LIMIT 0"));
			auto schema = probe.GetSchema();
			for (idx_t i = 0; i < schema.GetFieldCount(); i++) {
				names.push_back(std::string(schema.GetFieldName(i)));
			}
			probe.Drain();
		} catch (std::exception &ex) {
			throw InvalidInputException("Failed to read inlined-data table \"" + table_name +
			                            "\" while migrating to v1.1: " + std::string(ex.what()));
		}
		std::set<std::string> user_columns;
		for (idx_t i = 3; i < names.size(); i++) {
			user_columns.insert(Lower(names[i]));
		}
		bool unexpected_layout = names.size() < 3;
		for (idx_t i = 0; i < 3 && !unexpected_layout; i++) {
			auto name = Lower(names[i]);
			if (name == NEW_NAMES[i]) {
				continue;
			}
			if (name != OLD_NAMES[i]) {
				unexpected_layout = true;
				break;
			}
			if (user_columns.count(NEW_NAMES[i])) {
				throw InvalidInputException(
				    "Failed to rename inlined-data metadata columns while migrating to v1.1: table \"" +
				    user_table_name + "\" has a column \"" + NEW_NAMES[i] +
				    "\" colliding with the renamed metadata column. Rename the column and call "
				    "ducklake_flush_inlined_data() before migrating");
			}
			query += "ALTER TABLE {METADATA_CATALOG}." + SQLIdentifier(table_name) + " RENAME COLUMN " + OLD_NAMES[i] +
			         " TO " + NEW_NAMES[i] + ";\n";
		}
		if (unexpected_layout) {
			throw InvalidInputException("Failed to rename inlined-data metadata columns of \"" + table_name +
			                            "\" while migrating to v1.1: the table has an unexpected column layout");
		}
	}
	if (!query.empty()) {
		try {
			ExecuteAll(conn, Format(query));
		} catch (std::exception &ex) {
			throw InvalidInputException("Failed to rename inlined-data metadata columns while migrating to v1.1: " +
			                            std::string(ex.what()));
		}
	}
}

void DuckLakeDatabase::MigrateV10(Connection &conn, bool from_dev1) {
	auto run = [&](const std::string &sql, const std::string &what) {
		try {
			ExecuteAll(conn, Format(sql));
		} catch (std::exception &ex) {
			throw InvalidInputException(what + std::string(ex.what()));
		}
	};
	MigrateInlinedColumnNames(conn);
	run(MIGRATE_INLINED_SCHEMA_VERSIONS,
	    "Failed to add the schema versions of inlined-data tables while migrating to v1.1: ");
	run(MIGRATE_RENAMED_FIELD_DEFAULTS, "Failed to restore the defaults of renamed struct fields while migrating to "
	                                    "v1.1: ");
	std::string sql;
	for (auto &added : V1_1_ADDED_COLUMNS) {
		sql += std::string("ALTER TABLE {METADATA_CATALOG}.") + added[0] + " ADD COLUMN {IF_NOT_EXISTS} " + added[1] +
		       " " + added[2] + ";\n";
	}
	sql += V1_1_VIEW_COLUMN_TAG;
	sql += "UPDATE {METADATA_CATALOG}.ducklake_metadata SET value = '1.1' WHERE key = 'version';\n";
	run(MigrationSQL(sql, from_dev1), std::string("Failed to migrate DuckLake from v") +
	                                      (from_dev1 ? "1.1-dev1" : "1.0") + " to v1.1:");
}

void DuckLakeDatabase::MigrateToCurrentVersion(Connection &conn, std::string version) {
	auto run = [&](const std::string &sql, const std::string &from, const std::string &to) {
		try {
			ExecuteAll(conn, Format(sql));
		} catch (std::exception &ex) {
			throw InvalidInputException("Failed to migrate DuckLake from v" + from + " to v" + to + ":" +
			                            std::string(ex.what()));
		}
	};
	if (version == "0.1") {
		run(MIGRATE_V01, "0.1", "0.2");
		version = "0.2";
	}
	if (version == "0.2" || version == "0.3-dev1") {
		run(MigrationSQL(MIGRATE_V02, version != "0.2"), "0.2", "0.3");
		version = "0.3";
	}
	if (version == "0.3" || version == "0.4-dev1") {
		bool allow_failures = version != "0.3";
		run(MigrationSQL(MIGRATE_V03, allow_failures), "0.3", "0.4");
		try {
			ExecuteAll(conn, Format(MIGRATE_V03_SCHEMA_VERSIONS));
		} catch (std::exception &) {
			if (!allow_failures) {
				throw;
			}
		}
		version = "0.4";
	}
	run("UPDATE {METADATA_CATALOG}.ducklake_metadata SET value = '1.0' WHERE key "
	    "= 'version';",
	    "0.4", "1.0");
}

void DuckLakeDatabase::Initialize(Connection &conn, VirtualCatalog::AttachInput &input) {
	read_only = input.IsReadOnly();
	auto path = std::string(input.GetPath());
	if (auto metadata_path = GetTextOption(input, "metadata_path")) {
		path = *metadata_path;
	}
	metadata_catalog = GetTextOption(input, "metadata_catalog").value_or("__ducklake_metadata_" + name);
	metadata_schema = GetTextOption(input, "metadata_schema").value_or(std::string());
	pinned_version = GetTextOption(input, "snapshot_version");
	pinned_time = GetTextOption(input, "snapshot_time");
	if (pinned_version || pinned_time) {
		read_only = true;
		input.SetReadOnly();
	}
	auto given_data_path = GetTextOption(input, "data_path");
	// options this implementation accepts without acting on them: everything is
	// written to data files
	if (auto limit = GetTextOption(input, "data_inlining_row_limit")) {
		attach_inlining_limit = std::to_string(std::stoll(*limit));
	}
	for (auto option : {"override_data_path", "write_deletion_vectors",
	                    "automatic_migration", "busy_timeout", "metadata_parameters"}) {
		input.GetOption(option);
	}
	if (auto busy_timeout = input.GetOption("busy_timeout")) {
		conn.Execute("SELECT " + busy_timeout->ToSQLString() + "::UBIGINT").Drain();
	}
	if (auto encrypted = GetTextOption(input, "encrypted")) {
		if (Lower(*encrypted) == "true") {
			throw NotImplementedException("DuckLake on the stable C++ API does not support encryption yet");
		}
	}
	// the version a new DuckLake gets, or an existing one is migrated to
	std::optional<std::string> requested_version;
	if (auto version = GetTextOption(input, "ducklake_version")) {
		requested_version = WritableVersion(*version, "ducklake_version");
	} else {
		auto setting = input.GetContext().GetConfig().TryGetOption("ducklake_default_version");
		if (setting && !setting->value.IsNull()) {
			requested_version = WritableVersion(setting->value.ToText(), "ducklake_default_version");
		}
	}
	auto automatic_migration = GetTextOption(input, "automatic_migration");
	bool migrate = automatic_migration && Lower(*automatic_migration) == "true";
	auto meta_type = GetTextOption(input, "meta_type");
	// the other options named meta_<option> are options of the metadata database
	std::vector<std::string> metadata_options;
	for (auto option_name : input.GetOptionNames()) {
		auto option = Lower(std::string(option_name));
		if (option.rfind("meta_", 0) != 0 || option == "meta_type") {
			continue;
		}
		auto value = input.GetOption(option_name);
		metadata_options.push_back(SQLIdentifier(option.substr(5)) + " " + value->ToSQLString());
	}

	// attach the metadata database, unless it is attached already
	auto attached = FetchAll(
	    conn.Execute("SELECT count(*) FROM duckdb_databases() WHERE database_name = " + SQLString(metadata_catalog)));
	bool is_attached = GetInt(attached[0][0]) > 0;
	if (is_attached && !input.GetOption("metadata_catalog")) {
		// the metadata database of a DuckLake that ATTACH OR REPLACE replaces
		auto attached_path = FetchAll(conn.Execute("SELECT path FROM duckdb_databases() WHERE database_name = " +
		                                           SQLString(metadata_catalog)));
		if (!attached_path.empty() && !attached_path[0][0].IsNull() && GetText(attached_path[0][0]) != path) {
			conn.Execute("DETACH DATABASE " + SQLIdentifier(metadata_catalog)).Drain();
			is_attached = false;
		}
	}
	if (!is_attached && !input.GetOption("metadata_catalog")) {
		// a DuckLake attached before (and detached since) left its metadata
		// database attached: use it again
		auto by_path = FetchAll(conn.Execute(
		    "SELECT database_name FROM duckdb_databases() WHERE path = " + SQLString(path) + " AND NOT internal"));
		if (!by_path.empty()) {
			metadata_catalog = GetText(by_path[0][0]);
			is_attached = true;
		}
	}
	if (!is_attached) {
		// a path without a type prefix (e.g. sqlite:) is a DuckDB database
		auto colon = path.find(':');
		bool has_type = colon != std::string::npos && colon > 1 && path.find('/') > colon;
		std::vector<std::string> options;
		if (meta_type) {
			options.push_back("TYPE " + SQLIdentifier(*meta_type));
		} else if (!has_type) {
			options.push_back("TYPE duckdb");
		}
		if (read_only) {
			options.push_back("READ_ONLY");
		}
		options.insert(options.end(), metadata_options.begin(), metadata_options.end());
		std::string option_list;
		for (idx_t i = 0; i < options.size(); i++) {
			option_list += (i == 0 ? " (" : ", ") + options[i];
		}
		conn.Execute("ATTACH " + SQLString(path) + " AS " + SQLIdentifier(metadata_catalog) +
		             (option_list.empty() ? std::string() : option_list + ")"))
		    .Drain();
		owns_metadata_catalog = true;
	}
	auto exists = FetchAll(
	    conn.Execute("SELECT count(*) FROM duckdb_tables() WHERE database_name = " + SQLString(metadata_catalog) +
	                 (metadata_schema.empty() ? std::string() : " AND schema_name = " + SQLString(metadata_schema)) +
	                 " AND table_name = 'ducklake_metadata'"));
	if (GetInt(exists[0][0]) == 0) {
		// a read-only attach does not create a DuckLake unless asked to, which then fails on the read-only metadata
		auto create = GetTextOption(input, "create_if_not_exists");
		bool create_new = create ? Lower(*create) == "true" : !read_only;
		if (!create_new) {
			throw InvalidInputException("Existing DuckLake at metadata catalog \"" + path +
			                            "\" does not exist - and creating a new DuckLake is explicitly disabled");
		}
		data_path = DirectoryPath(given_data_path.value_or(path + ".files"));
		version = requested_version.value_or(DUCKLAKE_VERSION);
		std::string sql = "BEGIN TRANSACTION;\n";
		if (!metadata_schema.empty()) {
			sql += "CREATE SCHEMA IF NOT EXISTS {METADATA_CATALOG};\n";
		}
		sql += R"(
CREATE TABLE {METADATA_CATALOG}.ducklake_metadata(key VARCHAR NOT NULL, value VARCHAR NOT NULL, scope VARCHAR, scope_id BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_snapshot(snapshot_id BIGINT PRIMARY KEY, snapshot_time TIMESTAMPTZ, schema_version BIGINT, next_catalog_id BIGINT, next_file_id BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_snapshot_changes(snapshot_id BIGINT PRIMARY KEY, changes_made VARCHAR, author VARCHAR, commit_message VARCHAR, commit_extra_info VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_schema(schema_id BIGINT PRIMARY KEY, schema_uuid UUID, begin_snapshot BIGINT, end_snapshot BIGINT, schema_name VARCHAR, path VARCHAR, path_is_relative BOOLEAN);
CREATE TABLE {METADATA_CATALOG}.ducklake_table(table_id BIGINT, table_uuid UUID, begin_snapshot BIGINT, end_snapshot BIGINT, schema_id BIGINT, table_name VARCHAR, path VARCHAR, path_is_relative BOOLEAN);
CREATE TABLE {METADATA_CATALOG}.ducklake_view(view_id BIGINT, view_uuid UUID, begin_snapshot BIGINT, end_snapshot BIGINT, schema_id BIGINT, view_name VARCHAR, dialect VARCHAR, sql VARCHAR, column_aliases VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_tag(object_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT, key VARCHAR, value VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_column_tag(table_id BIGINT, column_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT, key VARCHAR, value VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_data_file(data_file_id BIGINT PRIMARY KEY, table_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT, file_order BIGINT, path VARCHAR, path_is_relative BOOLEAN, file_format VARCHAR, record_count BIGINT, file_size_bytes BIGINT, footer_size BIGINT, row_id_start BIGINT, partition_id BIGINT, encryption_key VARCHAR, mapping_id BIGINT, partial_max BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_file_column_stats(data_file_id BIGINT, table_id BIGINT, column_id BIGINT, column_size_bytes BIGINT, value_count BIGINT, null_count BIGINT, min_value VARCHAR, max_value VARCHAR, contains_nan BOOLEAN, extra_stats VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_file_variant_stats(data_file_id BIGINT, table_id BIGINT, column_id BIGINT, variant_path VARCHAR, shredded_type VARCHAR, column_size_bytes BIGINT, value_count BIGINT, null_count BIGINT, min_value VARCHAR, max_value VARCHAR, contains_nan BOOLEAN, extra_stats VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_delete_file(delete_file_id BIGINT PRIMARY KEY, table_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT, data_file_id BIGINT, path VARCHAR, path_is_relative BOOLEAN, format VARCHAR, delete_count BIGINT, file_size_bytes BIGINT, footer_size BIGINT, encryption_key VARCHAR, partial_max BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_column(column_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT, table_id BIGINT, column_order BIGINT, column_name VARCHAR, column_type VARCHAR, initial_default VARCHAR, default_value VARCHAR, nulls_allowed BOOLEAN, parent_column BIGINT, default_value_type VARCHAR, default_value_dialect VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_table_stats(table_id BIGINT, record_count BIGINT, next_row_id BIGINT, file_size_bytes BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_table_column_stats(table_id BIGINT, column_id BIGINT, contains_null BOOLEAN, contains_nan BOOLEAN, min_value VARCHAR, max_value VARCHAR, extra_stats VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_partition_info(partition_id BIGINT, table_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_partition_column(partition_id BIGINT, table_id BIGINT, partition_key_index BIGINT, column_id BIGINT, transform VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_file_partition_value(data_file_id BIGINT, table_id BIGINT, partition_key_index BIGINT, partition_value VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_files_scheduled_for_deletion(data_file_id BIGINT, path VARCHAR, path_is_relative BOOLEAN, schedule_start TIMESTAMPTZ);
CREATE TABLE {METADATA_CATALOG}.ducklake_inlined_data_tables(table_id BIGINT, table_name VARCHAR, schema_version BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_column_mapping(mapping_id BIGINT, table_id BIGINT, type VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_name_mapping(mapping_id BIGINT, column_id BIGINT, source_name VARCHAR, target_field_id BIGINT, parent_column BIGINT, is_partition BOOLEAN);
CREATE TABLE {METADATA_CATALOG}.ducklake_schema_versions(begin_snapshot BIGINT, schema_version BIGINT, table_id BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_macro(schema_id BIGINT, macro_id BIGINT, macro_name VARCHAR, begin_snapshot BIGINT, end_snapshot BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_macro_impl(macro_id BIGINT, impl_id BIGINT, dialect VARCHAR, sql VARCHAR, type VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_macro_parameters(macro_id BIGINT, impl_id BIGINT,column_id BIGINT, parameter_name VARCHAR, parameter_type VARCHAR, default_value VARCHAR, default_value_type VARCHAR);
CREATE TABLE {METADATA_CATALOG}.ducklake_sort_info(sort_id BIGINT, table_id BIGINT, begin_snapshot BIGINT, end_snapshot BIGINT);
CREATE TABLE {METADATA_CATALOG}.ducklake_sort_expression(sort_id BIGINT, table_id BIGINT, sort_key_index BIGINT, expression VARCHAR, dialect VARCHAR, sort_direction VARCHAR, null_order VARCHAR);
INSERT INTO {METADATA_CATALOG}.ducklake_snapshot VALUES (0, NOW(), 0, 1, 0);
INSERT INTO {METADATA_CATALOG}.ducklake_snapshot_changes VALUES (0, 'created_schema:"main"', NULL, NULL, NULL);
)";
		if (SupportsV1_1()) {
			for (auto &added : V1_1_ADDED_COLUMNS) {
				sql += std::string("ALTER TABLE {METADATA_CATALOG}.") + added[0] + " ADD COLUMN " + added[1] + " " +
				       added[2] + ";\n";
			}
			sql += MigrationSQL(V1_1_VIEW_COLUMN_TAG, false);
		}
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_metadata (key, value) "
		       "VALUES ('version', '" +
		       version + "'), ('created_by', 'DuckDB (stable C++ API)'), ('data_path', " +
		       SQLString(data_path) + "), ('encrypted', 'false');\n";
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_schema (schema_id, schema_uuid, begin_snapshot, end_snapshot, schema_name, path, path_is_relative) VALUES (0, " +
		       SQLString(GenerateUUID()) +
		       "::UUID, 0, NULL, 'main', 'main/', true);\nCOMMIT;\n";
		try {
			ExecuteAll(conn, Format(sql));
		} catch (...) {
			try {
				conn.Execute("ROLLBACK").Drain();
			} catch (...) {
			}
			throw;
		}
	} else {
		auto rows = FetchAll(conn.Execute(Format("SELECT key, value FROM {METADATA_CATALOG}.ducklake_metadata WHERE "
		                                         "scope IS NULL AND key IN ('version', 'data_path')")));
		for (auto &row : rows) {
			auto key = GetText(row[0]);
			if (key == "version") {
				auto catalog_version = GetText(row[1]);
				auto catalog_rank = VersionRank(catalog_version);
				if (catalog_rank < 0) {
					throw InvalidInputException("Unsupported ducklake_version '" + catalog_version + "'");
				}
				// like the original: a pinned version, else the latest when migrating, else the catalog's own
				std::string target;
				if (requested_version) {
					target = *requested_version;
				} else if (migrate) {
					target = DUCKLAKE_VERSION;
				} else if (catalog_version == DUCKLAKE_VERSION_1_0 || catalog_version == DUCKLAKE_VERSION) {
					target = catalog_version;
				} else {
					throw InvalidInputException("DuckLake catalog version mismatch: catalog version is " +
					                            catalog_version + ", but the extension requires version " +
					                            DUCKLAKE_VERSION +
					                            ". To automatically migrate, set AUTOMATIC_MIGRATION to TRUE when "
					                            "attaching.");
				}
				if (catalog_rank > VersionRank(target)) {
					throw InvalidInputException("DuckLake catalog version is '" + catalog_version +
					                            "', which is newer than the requested version '" + target +
					                            "'. Cannot downgrade a DuckLake catalog.");
				}
				if (catalog_rank < VersionRank(target) && !migrate) {
					throw InvalidInputException("DuckLake catalog version mismatch: catalog version is " +
					                            catalog_version + ", but the extension requires version " + target +
					                            ". To automatically migrate, set AUTOMATIC_MIGRATION to TRUE when "
					                            "attaching.");
				}
				if (catalog_rank < VersionRank(DUCKLAKE_VERSION_1_0)) {
					MigrateToCurrentVersion(conn, catalog_version);
					catalog_version = DUCKLAKE_VERSION_1_0;
				}
				if (VersionRank(catalog_version) < VersionRank(target)) {
					MigrateV10(conn, catalog_version == "1.1-dev1");
					catalog_version = DUCKLAKE_VERSION;
				}
				version = catalog_version;
			} else if (key == "data_path") {
				data_path = DirectoryPath(GetText(row[1]));
			}
		}
		if (given_data_path && !data_path.empty()) {
			auto given = DirectoryPath(*given_data_path);
			auto override_path = GetTextOption(input, "override_data_path");
			if (override_path && Lower(*override_path) == "true") {
				data_path = given;
			} else if (given != data_path) {
				throw InvalidConfigurationException(
				    "DATA_PATH parameter \"" + *given_data_path +
				    "\" does not match existing data path in the catalog \"" + data_path +
				    "\".\nYou can override the DATA_PATH by setting OVERRIDE_DATA_PATH to True.");
			}
		}
		if (data_path.empty()) {
			data_path = DirectoryPath(given_data_path.value_or(path + ".files"));
		}
	}
	// like the original, a snapshot to attach at must exist
	if (pinned_version) {
		auto rows = FetchAll(conn.Execute(
		    Format("SELECT count(*) FROM {METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_id = " +
		           std::to_string(std::stoll(*pinned_version)))));
		if (GetInt(rows[0][0]) == 0) {
			throw InvalidInputException("No snapshot found at version " + *pinned_version);
		}
	} else if (pinned_time) {
		auto rows = FetchAll(conn.Execute(
		    Format("SELECT count(*) FROM {METADATA_CATALOG}.ducklake_snapshot WHERE snapshot_time <= " +
		           SQLString(*pinned_time) + "::TIMESTAMPTZ")));
		if (GetInt(rows[0][0]) == 0) {
			throw InvalidInputException("No snapshot found at timestamp " + *pinned_time);
		}
	}
}

std::string DuckLakeDatabase::Format(const std::string &sql) const {
	auto replacement = SQLIdentifier(metadata_catalog);
	if (!metadata_schema.empty()) {
		replacement += "." + SQLIdentifier(metadata_schema);
	}
	static const std::string KEY = "{METADATA_CATALOG}";
	std::string result;
	size_t start = 0;
	while (true) {
		auto pos = sql.find(KEY, start);
		if (pos == std::string::npos) {
			result += sql.substr(start);
			break;
		}
		result += sql.substr(start, pos - start) + replacement;
		start = pos + KEY.size();
	}
	if (result.find("{INLINED_") != std::string::npos) {
		result = ReplaceText(result, "{INLINED_ROW_ID}", InlinedRowId());
		result = ReplaceText(result, "{INLINED_BEGIN}", InlinedBegin());
		result = ReplaceText(result, "{INLINED_END}", InlinedEnd());
	}
	return result;
}

DuckLakeDatabase &DuckLakeDatabase::Find(Context &context, const std::string &name) {
	auto database = VirtualCatalog::FindDatabase(context, DUCKLAKE_TYPE, name);
	if (!database) {
		throw InvalidInputException("Failed to find a DuckLake database named \"" + name + "\"");
	}
	return database->Cast<DuckLakeDatabase>();
}

std::unique_ptr<VirtualCatalogTransaction> DuckLakeDatabase::BeginTransaction(BeginTransactionInput &input) {
	return std::make_unique<DuckLakeTransaction>(*this, read_only || input.IsReadOnly());
}

VirtualSchemaEntry *DuckLakeDatabase::FindSchema(SchemaFindInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto at_clause = input.GetAtClause();
	auto at_snapshot =
	    at_clause ? transaction.ResolveAtClause(context, *at_clause) : transaction.GetSnapshot(context).id;
	auto &catalog = transaction.GetCatalogAt(context, at_snapshot);
	auto schema = catalog.FindSchema(std::string(input.GetName()));
	if (!schema) {
		return nullptr;
	}
	return &transaction.GetSchemaEntry(schema, at_snapshot);
}

void DuckLakeDatabase::ListSchemas(SchemaListInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	auto &catalog = transaction.GetCatalog(context);
	for (auto &schema : catalog.schemas) {
		if (!schema->dropped) {
			input.Add(transaction.GetSchemaEntry(schema, catalog.snapshot));
		}
	}
}

VirtualSchemaEntry &DuckLakeDatabase::CreateSchema(SchemaCreateInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("CREATE SCHEMA");
	auto &catalog = transaction.GetCatalog(context);
	auto schema = std::make_shared<DLSchemaState>();
	schema->name = std::string(input.GetName());
	schema->path = data_path + schema->name + "/";
	schema->created = true;
	catalog.schemas.push_back(schema);
	return transaction.GetSchemaEntry(schema, catalog.snapshot);
}

void DuckLakeDatabase::Checkpoint(Context &context, bool force) {
	// inlined data first, which can make many files to compact; the functions deleting files last, as most of
	// those files result from the compaction or the expired snapshots
	auto conn = context.Connect();
	for (auto function : {"ducklake_flush_inlined_data", "ducklake_expire_snapshots", "ducklake_merge_adjacent_files",
	                      "ducklake_rewrite_data_files", "ducklake_cleanup_old_files", "ducklake_delete_orphaned_files"}) {
		conn.Execute(std::string("CALL ") + function + "(" + SQLString(name) + ")").Drain();
	}
}

void DuckLakeDatabase::OnDetach(Context &context) {
	// the original detaches the metadata database it attached along with the
	// DuckLake
	if (owns_metadata_catalog) {
		context.Connect().Execute("DETACH DATABASE IF EXISTS " + SQLIdentifier(metadata_catalog)).Drain();
	}
}

void DuckLakeDatabase::DropSchema(VirtualSchemaEntry &schema_entry, SchemaDropInput &input) {
	auto &context = input.GetContext();
	auto &transaction = input.GetTransaction().Cast<DuckLakeTransaction>();
	transaction.CheckWritable("DROP SCHEMA");
	auto &catalog = transaction.GetCatalog(context);
	auto &schema = *schema_entry.Cast<DuckLakeSchema>().state;
	std::vector<DLTableState *> tables;
	std::vector<DLViewState *> views;
	for (auto &table : catalog.tables) {
		if (!table->dropped && table->schema.get() == &schema) {
			tables.push_back(table.get());
		}
	}
	for (auto &view : catalog.views) {
		if (!view->dropped && view->schema.get() == &schema) {
			views.push_back(view.get());
		}
	}
	std::vector<DLMacroState *> macros;
	for (auto &macro : catalog.macros) {
		if (!macro->dropped && macro->schema.get() == &schema) {
			macros.push_back(macro.get());
		}
	}
	if ((!tables.empty() || !views.empty() || !macros.empty()) && !input.IsCascade()) {
		throw InvalidInputException("Cannot drop schema \"" + schema.name +
		                            "\" because there are entries that depend on "
		                            "it. Use DROP...CASCADE to drop all "
		                            "dependents.");
	}
	for (auto table : tables) {
		transaction.RemoveUncommittedFiles(context, *table);
		table->new_files.clear();
		table->new_deletes.clear();
		table->dropped = true;
	}
	for (auto view : views) {
		view->dropped = true;
	}
	for (auto macro : macros) {
		macro->dropped = true;
	}
	schema.dropped = true;
}

} // namespace ducklake_v2
