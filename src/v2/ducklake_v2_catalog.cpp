#include "ducklake_v2.hpp"

#include <chrono>
#include <thread>
#include <regex>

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
		if (column.default_value) {
			info.SetColumnDefault(i, *column.default_value);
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
	return info;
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

} // namespace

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
			if (auto parameter_type = input.GetParameterType(o, i)) {
				parameter.type = ToDuckLakeType(*parameter_type);
			}
			if (auto default_sql = input.GetParameterDefault(o, i)) {
				auto sql = std::string(*default_sql);
				if (Lower(sql) == "null") {
					parameter.default_value_type = "null";
				} else if (IsLiteralSQL(sql)) {
					// a literal is stored as its value and type
					auto rows = transaction.Query(context, "SELECT (" + sql + ")::VARCHAR, typeof(" + sql + ")");
					parameter.default_value = rows[0][0].IsNull() ? "NULL" : GetText(rows[0][0]);
					parameter.default_value_type = ToDuckLakeType(context.GetFactory().ParseType(GetText(rows[0][1])));
				} else {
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
		auto column = MakeColumn(std::string(input.GetColumnName(i)), input.GetColumnType(i), table->next_column_id);
		column.nulls_allowed = !input.IsColumnNotNull(i);
		if (auto default_value = input.GetColumnDefault(i)) {
			column.default_value = std::string(*default_value);
		}
		table->columns.push_back(std::move(column));
	}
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
	ducklake_table.state->dropped = true;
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
		columns.push_back(MakeColumn(std::string(input.GetColumnName(i)), input.GetColumnType(i), next_id));
	}
	PlanParquetWrite(input, context, transaction, directory, columns, state->id, -1);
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

//! Changes `column` to `type`: the fields that stay keep their ids (matched by
//! name), new ones are numbered from next_id and the others are dropped.
//! Returns whether anything changed.
static bool EvolveColumn(DLColumn &column, const LogicalType &type, int64_t &next_id) {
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
		if (!IsWideningPromotion(column.type, new_type)) {
			throw InvalidInputException("Cannot change type of column " + column.name + " from " + column.DuckDBType() +
			                            " to " + type.ToText() + " - only widening type promotions are allowed");
		}
		column.type = new_type;
		return true;
	}
	bool changed = false;
	if (type_id == LogicalTypeId::LIST) {
		return EvolveColumn(column.children[0], type.GetListChildType(), next_id);
	}
	if (type_id == LogicalTypeId::MAP) {
		changed = EvolveColumn(column.children[0], type.GetMapKeyType(), next_id);
		return EvolveColumn(column.children[1], type.GetMapValueType(), next_id) || changed;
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
		changed = EvolveColumn(*existing, type.GetStructChildType(i), next_id) || changed;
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
	case Alteration::RENAME_TABLE:
		state_table.name = std::string(input.GetNewName());
		break;
	case Alteration::RENAME_COLUMN:
		state_table.columns[find_column(input.GetColumnName())].name = std::string(input.GetNewName());
		break;
	case Alteration::ADD_COLUMN: {
		auto column = MakeColumn(std::string(input.GetNewName()), input.GetColumnType(), state_table.next_column_id);
		if (auto default_value = input.GetColumnDefault()) {
			column.default_value = std::string(*default_value);
			column.initial_default = std::string(*default_value);
		}
		state_table.columns.push_back(std::move(column));
		break;
	}
	case Alteration::DROP_COLUMN: {
		auto index = find_column(input.GetColumnName());
		if (state_table.columns.size() == 1) {
			throw InvalidInputException("Cannot drop the last column of table \"" + state_table.name + "\"");
		}
		state_table.columns.erase(state_table.columns.begin() + static_cast<std::ptrdiff_t>(index));
		break;
	}
	case Alteration::SET_COLUMN_TYPE: {
		if (input.GetUsingExpression()) {
			throw NotImplementedException("Column type cannot be modified using an expression");
		}
		auto &column = find_field();
		auto evolved = column;
		if (!EvolveColumn(evolved, input.GetColumnType(), state_table.next_column_id)) {
			return;
		}
		column = std::move(evolved);
		break;
	}
	case Alteration::SET_COLUMN_DEFAULT: {
		auto &column = find_field();
		auto default_value = input.GetColumnDefault();
		if (default_value) {
			column.default_value = std::string(*default_value);
		} else {
			column.default_value.reset();
		}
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
		if (auto default_value = input.GetColumnDefault()) {
			field.default_value = std::string(*default_value);
			field.initial_default = std::string(*default_value);
		}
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
			throw InvalidInputException("DuckLake 1.0 does not support COMMENT ON COLUMN for views");
		}
		state_view->comment = comment;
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
    : database(database), read_only(read_only) {
}

DuckLakeTransaction::~DuckLakeTransaction() = default;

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

std::vector<std::vector<Value>> DuckLakeTransaction::Query(Context &context, const std::string &sql) {
	auto &connection = GetConnection(context);
	return FetchAll(connection.Execute(database.Format(sql)));
}

std::vector<std::vector<Value>> DuckLakeTransaction::Query(Context &context, const std::string &sql,
                                                           const std::vector<Value> &params) {
	auto &connection = GetConnection(context);
	auto statement = connection.ParseSQL(database.Format(sql)).Next();
	return FetchAll(connection.Execute(statement, params));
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
	auto value = at_clause.GetValue();
	std::vector<std::vector<Value>> rows;
	if (unit == "version") {
		rows = Query(context, "SELECT snapshot_id FROM {METADATA_CATALOG}.ducklake_snapshot "
		                      "WHERE snapshot_id = " +
		                          std::to_string(GetInt(value)));
	} else if (unit == "timestamp") {
		rows = Query(context, "SELECT max(snapshot_id) FROM {METADATA_CATALOG}.ducklake_snapshot "
		                      "WHERE snapshot_time <= " +
		                          SQLString(value.ToText()) + "::TIMESTAMPTZ HAVING count(*) > 0");
	} else {
		throw InvalidInputException("Unsupported AT clause unit - " + unit);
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
	                                "default_value, nulls_allowed, parent_column FROM "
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

void DuckLakeTransaction::LoadFiles(Context &context, DLTableState &table) {
	if (table.files_loaded) {
		return;
	}
	auto filter = SnapshotFilter(table.snapshot);
	auto rows = Query(context, "SELECT d.data_file_id, d.path, d.path_is_relative, "
	                           "d.record_count, d.file_size_bytes, "
	                           "d.footer_size, d.row_id_start, del.delete_file_id, del.path, "
	                           "del.path_is_relative, "
	                           "del.delete_count, d.partial_max FROM (SELECT * FROM "
	                           "{METADATA_CATALOG}.ducklake_data_file WHERE table_id = " +
	                               std::to_string(table.id) + " AND" + filter +
	                               ") d LEFT JOIN (SELECT * FROM "
	                               "{METADATA_CATALOG}.ducklake_delete_file WHERE table_id = " +
	                               std::to_string(table.id) + " AND" + filter +
	                               ") del ON d.data_file_id = del.data_file_id ORDER BY "
	                               "d.file_order ASC NULLS LAST, "
	                               "d.data_file_id ASC");
	for (auto &row : rows) {
		DLFile file;
		file.id = GetInt(row[0]);
		file.path = ResolvePath(table.path, GetText(row[1]), row[2].IsNull() || GetText(row[2]) == "true");
		file.record_count = GetInt(row[3], 0);
		file.file_size = GetInt(row[4], 0);
		file.footer_size = GetInt(row[5], 0);
		file.row_id_start = GetInt(row[6], 0);
		if (!row[7].IsNull()) {
			file.delete_file_id = GetInt(row[7]);
			file.delete_path = ResolvePath(table.path, GetText(row[8]), row[9].IsNull() || GetText(row[9]) == "true");
			file.delete_count = GetInt(row[10], 0);
		}
		file.partial_max = GetInt(row[11], -1);
		table.files.push_back(std::move(file));
	}
	table.files_loaded = true;
}

std::vector<DLFile> DuckLakeTransaction::GetFiles(Context &context, DLTableState &table) {
	std::lock_guard<std::mutex> guard(lock);
	LoadFiles(context, table);
	std::vector<DLFile> result = table.files;
	result.insert(result.end(), table.new_files.begin(), table.new_files.end());
	for (auto &file : result) {
		auto entry = table.new_deletes.find(file.path);
		if (entry != table.new_deletes.end()) {
			file.delete_path = entry->second.path;
			file.delete_count = entry->second.delete_count;
		}
	}
	return result;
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
		    HasColumnCommentChanges(table->columns) || !table->new_files.empty() || !table->new_deletes.empty()) {
			return true;
		}
	}
	for (auto &view : catalog->views) {
		if (view->created != view->dropped || (view->comment_changed && !view->dropped)) {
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

void DuckLakeTransaction::Commit(Context &context) {
	if (!conn) {
		return;
	}
	int64_t attempt = 0;
	double wait_ms = 0;
	auto has_changes = HasChanges();
	while (true) {
		try {
			if (has_changes) {
				WriteCommit(context);
			}
			conn->Execute("COMMIT").Drain();
			if (has_changes) {
				database.SetLastCommit(snapshot.id + 1);
			}
			break;
		} catch (std::exception &ex) {
			auto &config = context.GetConfig();
			auto max_retries = GetInt(config.GetOption("ducklake_max_retry_count").value, 10);
			if (attempt == 0) {
				wait_ms = std::stod(config.GetOption("ducklake_retry_wait_ms").value.ToText());
			}
			std::string message = ex.what();
			bool conflict =
			    message.find("onflict") != std::string::npos || message.find("Duplicate key") != std::string::npos;
			if (!conflict || !IsAppendOnly() || attempt >= max_retries) {
				try {
					conn->Execute("ROLLBACK").Drain();
				} catch (...) {
				}
				conn.reset();
				throw;
			}
			// another transaction committed first: append on top of its snapshot
			try {
				conn->Execute("ROLLBACK").Drain();
			} catch (...) {
			}
			conn.reset();
			std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(wait_ms * 1000)));
			wait_ms *= std::stod(config.GetOption("ducklake_retry_backoff").value.ToText());
			attempt++;
			snapshot_loaded = false;
			GetSnapshot(context);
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
		    HasColumnCommentChanges(table->columns) || !table->new_deletes.empty()) {
			return false;
		}
	}
	for (auto &view : catalog->views) {
		if (view->created || view->dropped || view->comment_changed) {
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

void DuckLakeTransaction::Rollback(Context &context) {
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

static void WriteColumns(std::string &sql, int64_t table_id, int64_t snapshot_id, const std::vector<DLColumn> &columns,
                         int64_t parent) {
	for (idx_t i = 0; i < columns.size(); i++) {
		auto &column = columns[i];
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_column (column_id, "
		       "begin_snapshot, end_snapshot, table_id, "
		       "column_order, column_name, column_type, initial_default, "
		       "default_value, nulls_allowed, "
		       "parent_column, default_value_type, default_value_dialect) VALUES (" +
		       std::to_string(column.id) + ", " + std::to_string(snapshot_id) + ", NULL, " + std::to_string(table_id) +
		       ", " + std::to_string(i + 1) + ", " + SQLString(column.name) + ", " + SQLString(column.type) + ", " +
		       OptionalText(column.initial_default) + ", " + OptionalText(column.default_value) + ", " +
		       (column.nulls_allowed ? "true" : "false") + ", " + (parent < 0 ? "NULL" : std::to_string(parent)) +
		       ", " + (column.default_value ? "'expression'" : "NULL") + ", " +
		       (column.default_value ? "'duckdb'" : "NULL") + ");\n";
		WriteColumns(sql, table_id, snapshot_id, column.children, column.id);
	}
}

//! The column ids of the paths the writer reports statistics by, e.g. "s"."a"
static void ColumnPaths(const std::vector<DLColumn> &columns, const std::string &prefix,
                        std::map<std::string, int64_t> &result) {
	for (auto &column : columns) {
		auto path = prefix + (prefix.empty() ? "" : ".") + SQLIdentifier(column.name);
		if (column.children.empty()) {
			result[path] = column.id;
		}
		ColumnPaths(column.children, path, result);
	}
}

static std::string StatText(const std::map<std::string, std::string> &stats, const char *name, bool quote) {
	auto entry = stats.find(name);
	if (entry == stats.end()) {
		return "NULL";
	}
	return quote ? SQLString(entry->second) : entry->second;
}

void DuckLakeTransaction::WriteCommit(Context &context) {
	auto snapshot_id = snapshot.id + 1;
	auto next_catalog_id = snapshot.next_catalog_id;
	auto next_file_id = snapshot.next_file_id;
	bool schema_changed = false;
	std::vector<std::string> changes;
	auto snap = std::to_string(snapshot_id);
	std::string sql;

	for (auto &schema : catalog->schemas) {
		if (schema->created && !schema->dropped) {
			schema->id = next_catalog_id++;
			schema_changed = true;
			changes.push_back("created_schema:" + SQLIdentifier(schema->name));
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_schema VALUES (" + std::to_string(schema->id) + ", " +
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
		}
		if (view->comment_changed && !view->dropped) {
			schema_changed = true;
			if (!view->created) {
				changes.push_back("altered_view:" + std::to_string(view->id));
			}
			WriteCommentTag(sql, snap, std::to_string(view->id), view->comment);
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
			for (auto name : {"ducklake_table", "ducklake_column", "ducklake_data_file", "ducklake_delete_file"}) {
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
				sql += "UPDATE {METADATA_CATALOG}.ducklake_table SET end_snapshot = " + snap +
				       " WHERE table_id = " + table_id + " AND end_snapshot IS NULL;\n";
				sql += "UPDATE {METADATA_CATALOG}.ducklake_column SET end_snapshot = " + snap +
				       " WHERE table_id = " + table_id + " AND end_snapshot IS NULL;\n";
			}
			sql += "INSERT INTO {METADATA_CATALOG}.ducklake_table VALUES (" + table_id + ", " + SQLString(table->uuid) +
			       "::UUID, " + snap + ", NULL, " + std::to_string(table->schema->id) + ", " + SQLString(table->name) +
			       ", " + SQLString(table->stored_path) + ", true);\n";
			WriteColumns(sql, table->id, snapshot_id, table->columns, -1);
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
			changes.push_back("inserted_into_table:" + table_id);
			std::map<std::string, int64_t> paths;
			ColumnPaths(table->columns, std::string(), paths);
			int64_t record_count = 0;
			int64_t file_size = 0;
			auto row_id_start = Query(context, "SELECT next_row_id FROM {METADATA_CATALOG}.ducklake_table_stats "
			                                   "WHERE table_id = " +
			                                       table_id);
			int64_t next_row_id = row_id_start.empty() ? 0 : GetInt(row_id_start[0][0], 0);
			for (auto &file : table->new_files) {
				file.id = next_file_id++;
				file.row_id_start = next_row_id;
				next_row_id += file.record_count;
				record_count += file.record_count;
				file_size += file.file_size;
				auto relative = file.path.rfind(table->path, 0) == 0;
				auto stored = relative ? file.path.substr(table->path.size()) : file.path;
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_data_file "
				       "(data_file_id, table_id, begin_snapshot, "
				       "end_snapshot, file_order, path, path_is_relative, file_format, "
				       "record_count, "
				       "file_size_bytes, footer_size, row_id_start) VALUES (" +
				       std::to_string(file.id) + ", " + table_id + ", " + snap + ", NULL, NULL, " + SQLString(stored) +
				       ", " + (relative ? "true" : "false") + ", 'parquet', " + std::to_string(file.record_count) +
				       ", " + std::to_string(file.file_size) + ", " + std::to_string(file.footer_size) + ", " +
				       std::to_string(file.row_id_start) + ");\n";
				for (auto &stats : file.column_statistics) {
					auto column = paths.find(stats.first);
					if (column == paths.end()) {
						continue;
					}
					auto &values = stats.second;
					sql += "INSERT INTO {METADATA_CATALOG}.ducklake_file_column_stats "
					       "VALUES (" +
					       std::to_string(file.id) + ", " + table_id + ", " + std::to_string(column->second) + ", " +
					       StatText(values, "column_size_bytes", false) + ", NULL, " +
					       StatText(values, "null_count", false) + ", " + StatText(values, "min", true) + ", " +
					       StatText(values, "max", true) + ", " + StatText(values, "contains_nan", false) +
					       ", NULL);\n";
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
				auto relative = delete_file.path.rfind(table->path, 0) == 0;
				auto stored = relative ? delete_file.path.substr(table->path.size()) : delete_file.path;
				sql += "INSERT INTO {METADATA_CATALOG}.ducklake_delete_file "
				       "(delete_file_id, table_id, "
				       "begin_snapshot, end_snapshot, data_file_id, path, "
				       "path_is_relative, format, delete_count, "
				       "file_size_bytes, footer_size) VALUES (" +
				       std::to_string(next_file_id++) + ", " + table_id + ", " + snap + ", NULL, " +
				       std::to_string(file->second->id) + ", " + SQLString(stored) + ", " +
				       (relative ? "true" : "false") + ", 'parquet', " + std::to_string(delete_file.delete_count) +
				       ", " + std::to_string(delete_file.file_size) + ", " + std::to_string(delete_file.footer_size) +
				       ");\n";
			}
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
	sql += "INSERT INTO {METADATA_CATALOG}.ducklake_snapshot_changes VALUES (" + snap + ", " + SQLString(changes_made) +
	       ", NULL, NULL, NULL);\n";
	if (schema_changed) {
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_schema_versions VALUES (" + snap + ", " +
		       std::to_string(schema_version) + ", NULL);\n";
	}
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
	for (auto option : {"data_inlining_row_limit", "override_data_path", "write_deletion_vectors",
	                    "automatic_migration", "busy_timeout", "metadata_parameters"}) {
		input.GetOption(option);
	}
	if (auto encrypted = GetTextOption(input, "encrypted")) {
		if (Lower(*encrypted) == "true") {
			throw NotImplementedException("DuckLake on the stable C++ API does not support encryption yet");
		}
	}
	if (auto version = GetTextOption(input, "ducklake_version")) {
		if (*version != DUCKLAKE_VERSION) {
			throw InvalidInputException("Unsupported ducklake_version \"" + *version + "\": this DuckLake writes " +
			                            DUCKLAKE_VERSION + " only");
		}
	}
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
	}
	auto exists = FetchAll(
	    conn.Execute("SELECT count(*) FROM duckdb_tables() WHERE database_name = " + SQLString(metadata_catalog) +
	                 (metadata_schema.empty() ? std::string() : " AND schema_name = " + SQLString(metadata_schema)) +
	                 " AND table_name = 'ducklake_metadata'"));
	if (GetInt(exists[0][0]) == 0) {
		if (read_only) {
			throw InvalidInputException("Cannot create a DuckLake in read-only mode: \"" + path +
			                            "\" holds no DuckLake metadata");
		}
		auto create = GetTextOption(input, "create_if_not_exists");
		if (create && Lower(*create) == "false") {
			throw InvalidInputException("DuckLake \"" + path + "\" does not exist");
		}
		data_path = DirectoryPath(given_data_path.value_or(path + ".files"));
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
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_metadata (key, value) "
		       "VALUES ('version', '" +
		       std::string(DUCKLAKE_VERSION) + "'), ('created_by', 'DuckDB (stable C++ API)'), ('data_path', " +
		       SQLString(data_path) + "), ('encrypted', 'false');\n";
		sql += "INSERT INTO {METADATA_CATALOG}.ducklake_schema VALUES (0, " + SQLString(GenerateUUID()) +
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
				auto version = GetText(row[1]);
				if (version != DUCKLAKE_VERSION) {
					throw NotImplementedException("This DuckLake has version " + version + ", this DuckLake reads " +
					                              DUCKLAKE_VERSION + " only");
				}
			} else if (key == "data_path") {
				data_path = DirectoryPath(GetText(row[1]));
			}
		}
		if (data_path.empty()) {
			data_path = DirectoryPath(given_data_path.value_or(path + ".files"));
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
	if ((!tables.empty() || !views.empty()) && !input.IsCascade()) {
		throw InvalidInputException("Cannot drop schema \"" + schema.name +
		                            "\" because there are entries that depend on "
		                            "it. Use DROP...CASCADE to drop all "
		                            "dependents.");
	}
	for (auto table : tables) {
		table->dropped = true;
	}
	for (auto view : views) {
		view->dropped = true;
	}
	schema.dropped = true;
}

} // namespace ducklake_v2
