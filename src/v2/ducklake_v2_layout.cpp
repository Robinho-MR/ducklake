#include "ducklake_v2.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>

namespace ducklake_v2 {

namespace {

std::string Trim(const std::string &text) {
	auto begin = text.find_first_not_of(" \t\n\r");
	if (begin == std::string::npos) {
		return std::string();
	}
	auto end = text.find_last_not_of(" \t\n\r");
	return text.substr(begin, end - begin + 1);
}

//! Splits a list at the commas outside of parentheses and quotes
std::vector<std::string> SplitArguments(const std::string &text) {
	std::vector<std::string> result;
	std::string current;
	idx_t depth = 0;
	char quote = 0;
	for (auto c : text) {
		if (quote) {
			current += c;
			if (c == quote) {
				quote = 0;
			}
			continue;
		}
		if (c == '\'' || c == '"') {
			quote = c;
		} else if (c == '(') {
			depth++;
		} else if (c == ')') {
			depth--;
		} else if (c == ',' && depth == 0) {
			result.push_back(Trim(current));
			current.clear();
			continue;
		}
		current += c;
	}
	if (!Trim(current).empty() || !result.empty()) {
		result.push_back(Trim(current));
	}
	return result;
}

//! The name of an unquoted or quoted identifier, or nothing when the text is
//! not one. A qualified name throws, as the original does.
std::optional<std::string> ParseColumnName(const std::string &text) {
	std::string name;
	bool qualified = false;
	idx_t i = 0;
	while (i < text.size()) {
		if (text[i] == '"') {
			i++;
			while (i < text.size()) {
				if (text[i] == '"') {
					if (i + 1 < text.size() && text[i + 1] == '"') {
						name += '"';
						i += 2;
						continue;
					}
					break;
				}
				name += text[i++];
			}
			if (i >= text.size()) {
				return std::nullopt;
			}
			i++;
		} else {
			auto start = i;
			while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) {
				i++;
			}
			if (i == start || std::isdigit(static_cast<unsigned char>(text[start]))) {
				return std::nullopt;
			}
			name += text.substr(start, i - start);
		}
		if (i < text.size()) {
			if (text[i] != '.') {
				return std::nullopt;
			}
			qualified = true;
			name.clear();
			i++;
		}
	}
	if (name.empty()) {
		return std::nullopt;
	}
	if (qualified) {
		throw InvalidInputException("Unexpected qualified column reference - only "
		                            "unqualified columns are supported");
	}
	return name;
}

const DLColumn *FindColumn(const std::vector<DLColumn> &columns, const std::string &name) {
	auto lower = Lower(name);
	for (auto &column : columns) {
		if (Lower(column.name) == lower) {
			return &column;
		}
	}
	return nullptr;
}

const DLColumn *FindColumnById(const std::vector<DLColumn> &columns, int64_t id) {
	for (auto &column : columns) {
		if (column.id == id) {
			return &column;
		}
	}
	return nullptr;
}

bool IsTransformName(const std::string &name) {
	static const char *const NAMES[] = {"year",       "month",       "day",       "hour",
	                                    "epoch_year", "epoch_month", "epoch_day", "epoch_hour"};
	return std::find_if(std::begin(NAMES), std::end(NAMES), [&](const char *n) { return name == n; }) !=
	       std::end(NAMES);
}

//! The transform of a partition key without its argument, e.g. bucket for
//! bucket(4)
std::string TransformName(const std::string &transform) {
	auto paren = transform.find('(');
	return paren == std::string::npos ? transform : transform.substr(0, paren);
}

struct ColumnReference {
	idx_t start;
	idx_t end;
	std::string name;
};

//! The identifiers an expression references as columns, with their positions:
//! not function names, named arguments, types, keywords or literals
std::vector<ColumnReference> FindColumnReferences(const std::string &text) {
	static const char *const KEYWORDS[] = {
	    "and",    "or",   "not",       "is",    "null",     "true",    "false",   "case",    "when",  "then",  "else",
	    "end",    "in",   "like",      "ilike", "glob",     "between", "asc",     "desc",    "nulls", "first", "last",
	    "cast",   "as",   "distinct",  "from",  "interval", "collate", "similar", "escape",  "any",   "all",   "some",
	    "exists", "over", "partition", "by",    "order",    "rows",    "range",   "try_cast"};
	std::vector<ColumnReference> result;
	bool after_type_marker = false;
	idx_t i = 0;
	while (i < text.size()) {
		auto c = text[i];
		if (c == '\'') {
			for (i++; i < text.size() && text[i] != '\''; i++) {
			}
			i++;
			continue;
		}
		if (c == ':' && i + 1 < text.size() && text[i + 1] == ':') {
			after_type_marker = true;
			i += 2;
			continue;
		}
		std::string word;
		bool quoted = false;
		auto start = i;
		if (c == '"') {
			quoted = true;
			for (i++; i < text.size(); i++) {
				if (text[i] == '"') {
					if (i + 1 < text.size() && text[i + 1] == '"') {
						word += '"';
						i++;
						continue;
					}
					break;
				}
				word += text[i];
			}
			i++;
		} else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
			while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '_')) {
				i++;
			}
			word = text.substr(start, i - start);
		} else if (std::isdigit(static_cast<unsigned char>(c))) {
			while (i < text.size() && (std::isalnum(static_cast<unsigned char>(text[i])) || text[i] == '.')) {
				i++;
			}
			continue;
		} else {
			if (!std::isspace(static_cast<unsigned char>(c))) {
				after_type_marker = false;
			}
			i++;
			continue;
		}
		auto end = std::min<idx_t>(i, text.size());
		auto next = text.find_first_not_of(" \t\n\r", end);
		bool is_call = next != std::string::npos && text[next] == '(';
		bool is_qualifier = next != std::string::npos && text[next] == '.';
		bool is_named_argument =
		    next != std::string::npos && next + 1 < text.size() &&
		    ((text[next] == ':' && text[next + 1] == '=') || (text[next] == '=' && text[next + 1] == '>'));
		auto lower = Lower(word);
		bool is_keyword = !quoted && std::find_if(std::begin(KEYWORDS), std::end(KEYWORDS),
		                                          [&](const char *k) { return lower == k; }) != std::end(KEYWORDS);
		if (after_type_marker) {
			after_type_marker = false;
			continue;
		}
		if (!quoted && lower == "as") {
			after_type_marker = true;
			continue;
		}
		if (is_call || is_qualifier || is_named_argument || is_keyword) {
			continue;
		}
		result.push_back(ColumnReference {start, end, word});
	}
	return result;
}

std::vector<std::string> ReferencedColumns(const std::string &text) {
	std::vector<std::string> result;
	for (auto &reference : FindColumnReferences(text)) {
		if (std::find(result.begin(), result.end(), reference.name) == result.end()) {
			result.push_back(reference.name);
		}
	}
	return result;
}

bool EndsWithWord(const std::string &text, const std::string &word) {
	if (text.size() <= word.size()) {
		return false;
	}
	auto tail = Lower(text.substr(text.size() - word.size()));
	return tail == word && std::isspace(static_cast<unsigned char>(text[text.size() - word.size() - 1]));
}

} // namespace

std::vector<DLPartitionField> ParsePartitionKeys(const std::vector<std::string> &keys,
                                                 const std::vector<DLColumn> &columns, const std::string &version) {
	std::vector<DLPartitionField> result;
	for (auto &key_text : keys) {
		auto key = Trim(key_text);
		DLPartitionField field;
		std::string column_name;
		auto paren = key.find('(');
		std::optional<std::string> function;
		if (paren != std::string::npos && key.back() == ')') {
			// the parser renders the function name quoted, e.g. "year"(ts)
			function = ParseColumnName(Trim(key.substr(0, paren)));
		}
		if (function) {
			auto name = Lower(*function);
			auto arguments = SplitArguments(key.substr(paren + 1, key.size() - paren - 2));
			if (name == "bucket") {
				if (arguments.size() != 2) {
					throw InvalidInputException("Expected bucket(bucket_count, column), but got " + key);
				}
				auto &count_text = arguments[0];
				bool numeric = !count_text.empty();
				for (idx_t i = 0; i < count_text.size(); i++) {
					auto c = count_text[i];
					if (!(std::isdigit(static_cast<unsigned char>(c)) || (i == 0 && (c == '-' || c == '+')))) {
						numeric = false;
					}
				}
				if (!numeric) {
					if (ParseColumnName(count_text)) {
						throw InvalidInputException("Bucket count must be a constant integer, got " + key);
					}
					throw InvalidInputException("Bucket count must be an integer");
				}
				auto column = ParseColumnName(arguments[1]);
				if (!column) {
					throw InvalidInputException("Expected bucket(bucket_count, column), but got " + key);
				}
				long long bucket_count;
				try {
					bucket_count = std::stoll(count_text);
				} catch (std::exception &) {
					throw InvalidInputException("Bucket count cannot exceed " +
					                            std::to_string(std::numeric_limits<int32_t>::max()));
				}
				if (bucket_count <= 0) {
					throw InvalidInputException("Bucket count must be positive");
				}
				if (bucket_count > std::numeric_limits<int32_t>::max()) {
					throw InvalidInputException("Bucket count cannot exceed " +
					                            std::to_string(std::numeric_limits<int32_t>::max()));
				}
				field.transform = "bucket(" + std::to_string(bucket_count) + ")";
				column_name = *column;
			} else {
				if (name == "cast" || name == "try_cast") {
					throw NotImplementedException("Unsupported partition key " + key +
					                              " - only identity columns and "
					                              "year/month/day/hour/epoch_year/epoch_month/epoch_day/epoch_hour/"
					                              "bucket are supported");
				}
				if (!IsTransformName(name)) {
					throw NotImplementedException("Unsupported partition function " + name +
					                              " - only year, month, day, hour, epoch_year, epoch_month, "
					                              "epoch_day, epoch_hour, and bucket are supported");
				}
				if (name.rfind("epoch_", 0) == 0 && version == DUCKLAKE_VERSION_1_0) {
					throw InvalidInputException("DuckLake " + version + " does not support the " + name +
					                            " partition transform - attach with AUTOMATIC_MIGRATION set to TRUE "
					                            "to migrate the catalog to a newer version");
				}
				std::optional<std::string> column;
				if (arguments.size() == 1) {
					column = ParseColumnName(arguments[0]);
				}
				if (!column) {
					throw NotImplementedException("Expected " + name + "(column), but got " + key);
				}
				field.transform = name;
				column_name = *column;
			}
		} else {
			auto column = ParseColumnName(key);
			if (!column) {
				throw NotImplementedException("Unsupported partition key " + key +
				                              " - only identity columns and "
				                              "year/month/day/hour/epoch_year/epoch_month/epoch_day/epoch_hour/"
				                              "bucket are supported");
			}
			field.transform = "identity";
			column_name = *column;
		}
		auto column = FindColumn(columns, column_name);
		if (!column) {
			throw InvalidInputException("Unexpected partition key - column \"" + column_name + "\" does not exist");
		}
		if (column->type == "null" || Lower(column->DuckDBType()) == "null") {
			throw InvalidInputException("Column \"" + column_name +
			                            "\" has type NULL and cannot be used as a partition key");
		}
		field.column_id = column->id;
		for (auto &existing : result) {
			if (existing == field) {
				throw BinderException("Duplicate partition key: expression \"" + key +
				                      "\" matches an earlier partition key");
			}
		}
		result.push_back(std::move(field));
	}
	return result;
}

std::vector<DLSortField> ParseSortKeys(const std::vector<std::string> &keys, const std::vector<DLColumn> &columns) {
	std::vector<DLSortField> result;
	std::vector<std::string> missing;
	for (auto &key_text : keys) {
		auto key = Trim(key_text);
		DLSortField field;
		if (EndsWithWord(key, "nulls first")) {
			field.null_order = "NULLS_FIRST";
			key = Trim(key.substr(0, key.size() - strlen("nulls first")));
		} else if (EndsWithWord(key, "nulls last")) {
			key = Trim(key.substr(0, key.size() - strlen("nulls last")));
		}
		if (EndsWithWord(key, "desc")) {
			field.direction = "DESC";
			key = Trim(key.substr(0, key.size() - strlen("desc")));
		} else if (EndsWithWord(key, "asc")) {
			key = Trim(key.substr(0, key.size() - strlen("asc")));
		}
		field.expression = key;
		for (auto &name : ReferencedColumns(key)) {
			if (!FindColumn(columns, name) && std::find(missing.begin(), missing.end(), name) == missing.end()) {
				missing.push_back(name);
			}
		}
		result.push_back(std::move(field));
	}
	if (!missing.empty()) {
		std::string names;
		for (idx_t i = 0; i < missing.size(); i++) {
			names += (i == 0 ? "" : ", ") + missing[i];
		}
		throw BinderException("Columns in the SET SORTED BY statement were not "
		                      "found in the DuckLake table. "
		                      "Unmatched columns were: " +
		                      names);
	}
	return result;
}

std::string RenameColumnReferences(const std::string &expression, const std::string &old_name,
                                   const std::string &new_name) {
	auto lower = Lower(old_name);
	bool plain = !new_name.empty() && !std::isdigit(static_cast<unsigned char>(new_name[0]));
	for (auto c : new_name) {
		if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_')) {
			plain = false;
		}
	}
	plain = plain && FindColumnReferences(new_name).size() == 1;
	auto replacement = plain ? new_name : SQLIdentifier(new_name);
	auto result = expression;
	auto references = FindColumnReferences(expression);
	for (auto it = references.rbegin(); it != references.rend(); ++it) {
		if (Lower(it->name) == lower) {
			result.replace(it->start, it->end - it->start, replacement);
		}
	}
	return result;
}

std::vector<std::string> PartitionKeyNames(const std::vector<DLPartitionField> &partition,
                                           const std::vector<DLColumn> &columns) {
	std::vector<std::string> result;
	auto used = [&](const std::string &name) {
		auto lower = Lower(name);
		return std::find_if(result.begin(), result.end(),
		                    [&](const std::string &existing) { return Lower(existing) == lower; }) != result.end();
	};
	for (auto &field : partition) {
		auto column = FindColumnById(columns, field.column_id);
		auto field_name = column ? column->name : std::to_string(field.column_id);
		auto prefix = field.transform == "identity" ? field_name : TransformName(field.transform);
		std::string name = prefix;
		if (used(name)) {
			auto base = prefix + "_" + field_name;
			name = base;
			for (int counter = 2; used(name); counter++) {
				name = base + "_" + std::to_string(counter);
			}
		}
		result.push_back(name);
	}
	return result;
}

std::string SortOrderBy(const std::vector<DLSortField> &sort) {
	std::string result;
	for (idx_t i = 0; i < sort.size(); i++) {
		auto &field = sort[i];
		result += (i == 0 ? "" : ", ") + field.expression + " " + field.direction +
		          (field.null_order == "NULLS_FIRST" ? " NULLS FIRST" : " NULLS LAST");
	}
	return result;
}

void CheckDropColumn(const DLTableState &table, const DLColumn &column) {
	for (auto &field : table.partition) {
		if (field.column_id == column.id) {
			throw InvalidInputException("Cannot drop column \"" + column.name +
			                            "\" - the table is partitioned by this column. Reset or change the "
			                            "partitioning on this table in order to drop this column");
		}
	}
	auto lower = Lower(column.name);
	for (auto &field : table.sort) {
		for (auto &name : ReferencedColumns(field.expression)) {
			if (Lower(name) == lower) {
				throw InvalidInputException("Cannot drop column \"" + column.name +
				                            "\" - the table is sorted by this column. Reset or change the sort "
				                            "order on this table in order to drop this column");
			}
		}
	}
}

std::map<std::string, std::string> ParseTableOptions(Connection &conn,
                                                     const std::vector<std::pair<std::string, Value>> &options) {
	std::map<std::string, std::string> result;
	for (auto &entry : options) {
		auto option = Lower(entry.first);
		if (entry.second.IsNull()) {
			if (!IsDuckLakeOption(option)) {
				throw NotImplementedException("Unsupported option " + option);
			}
			throw BinderException("Table option \"" + entry.first + "\" requires a value");
		}
		auto stored = NormalizeOption(conn, option, entry.second);
		if (option == "expire_older_than" || option == "delete_older_than") {
			throw InvalidInputException("The '" + option +
			                            "' option can only be set globally, not for "
			                            "a specific schema or table");
		}
		result[option] = stored;
	}
	return result;
}

void CheckResetOptions(const std::vector<std::string> &options) {
	for (auto &name : options) {
		auto option = Lower(name);
		if (!IsDuckLakeOption(option)) {
			throw NotImplementedException("Unsupported option " + option);
		}
		if (option == "expire_older_than" || option == "delete_older_than") {
			throw InvalidInputException("The '" + option +
			                            "' option can only be set globally, not for "
			                            "a specific schema or table");
		}
	}
}

std::map<int64_t, std::string> LeafColumnPaths(const std::vector<DLColumn> &columns) {
	std::map<int64_t, std::string> result;
	std::vector<std::pair<const DLColumn *, std::string>> stack;
	for (auto it = columns.rbegin(); it != columns.rend(); ++it) {
		stack.emplace_back(&*it, SQLIdentifier(it->name));
	}
	while (!stack.empty()) {
		auto entry = stack.back();
		stack.pop_back();
		if (entry.first->children.empty()) {
			result[entry.first->id] = entry.second;
			continue;
		}
		auto &children = entry.first->children;
		for (auto it = children.rbegin(); it != children.rend(); ++it) {
			stack.emplace_back(&*it, entry.second + "." + SQLIdentifier(it->name));
		}
	}
	return result;
}

std::string RenamedColumnPrefix() {
	return "__ducklake_column_";
}

std::map<int64_t, std::map<std::string, std::string>>
StatisticsByColumnId(const std::vector<DLColumn> &columns,
                     const std::map<std::string, std::map<std::string, std::string>> &statistics) {
	std::map<std::string, int64_t> ids;
	for (auto &entry : LeafColumnPaths(columns)) {
		ids[entry.second] = entry.first;
	}
	std::map<int64_t, std::map<std::string, std::string>> result;
	auto prefix = "\"" + RenamedColumnPrefix();
	for (auto &entry : statistics) {
		auto path = entry.first;
		if (path.rfind(prefix, 0) == 0) {
			// a column the write renamed: its path begins with its id
			auto end = path.find('"', prefix.size());
			int64_t column_id = -1;
			try {
				column_id = std::stoll(path.substr(prefix.size(), end - prefix.size()));
			} catch (std::exception &) {
			}
			for (auto &column : columns) {
				if (column.id == column_id && end != std::string::npos) {
					path = SQLIdentifier(column.name) + path.substr(end + 1);
				}
			}
		}
		auto id = ids.find(path);
		if (id != ids.end()) {
			auto &stats = result[id->second];
			stats = entry.second;
			auto nan = stats.find("has_nan");
			if (nan != stats.end()) {
				stats["contains_nan"] = nan->second;
			}
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// murmur3_32: the Iceberg-compatible hash of the bucket transform
//===--------------------------------------------------------------------===//
namespace {

int32_t Murmur3(const uint8_t *data, idx_t len) {
	const idx_t nblocks = len / 4;
	uint32_t h1 = 0;
	const uint32_t c1 = 0xcc9e2d51;
	const uint32_t c2 = 0x1b873593;
	for (idx_t i = 0; i < nblocks; i++) {
		uint32_t k1;
		memcpy(&k1, data + i * 4, sizeof(uint32_t));
		k1 *= c1;
		k1 = (k1 << 15) | (k1 >> 17);
		k1 *= c2;
		h1 ^= k1;
		h1 = (h1 << 13) | (h1 >> 19);
		h1 = h1 * 5 + 0xe6546b64;
	}
	auto tail = data + nblocks * 4;
	uint32_t k1 = 0;
	switch (len & 3) {
	case 3:
		k1 ^= static_cast<uint32_t>(tail[2]) << 16;
		// fall through
	case 2:
		k1 ^= static_cast<uint32_t>(tail[1]) << 8;
		// fall through
	case 1:
		k1 ^= static_cast<uint32_t>(tail[0]);
		k1 *= c1;
		k1 = (k1 << 15) | (k1 >> 17);
		k1 *= c2;
		h1 ^= k1;
		break;
	default:
		break;
	}
	h1 ^= static_cast<uint32_t>(len);
	h1 ^= h1 >> 16;
	h1 *= 0x85ebca6b;
	h1 ^= h1 >> 13;
	h1 *= 0xc2b2ae35;
	h1 ^= h1 >> 16;
	return static_cast<int32_t>(h1);
}

template <class T>
int32_t HashValue(T value) {
	return Murmur3(reinterpret_cast<const uint8_t *>(&value), sizeof(T));
}

template <class T, class F>
void Murmur3Exec(ScalarFunction::ExecInput &input, F &&hash) {
	auto in = input.GetArg(0);
	auto out = input.GetResult();
	auto view = in.GetView();
	auto validity = out.GetValidityMutable();
	auto *values = out.GetDataMutable<int32_t>();
	for (idx_t i = 0; i < input.GetRowCount(); i++) {
		if (!view.IsValid(i)) {
			validity.SetInvalid(i);
			continue;
		}
		values[i] = hash(view.Data<T>()[view.SelAt(i)]);
	}
}

void Murmur3Integer(ScalarFunction::ExecInput &input) {
	Murmur3Exec<int64_t>(input, [](int64_t value) { return HashValue<int64_t>(value); });
}

void Murmur3Boolean(ScalarFunction::ExecInput &input) {
	Murmur3Exec<bool>(input, [](bool value) { return HashValue<int64_t>(value ? 1 : 0); });
}

void Murmur3Double(ScalarFunction::ExecInput &input) {
	Murmur3Exec<double>(input, [](double value) { return HashValue<double>(value == 0.0 ? 0.0 : value); });
}

void Murmur3Text(ScalarFunction::ExecInput &input) {
	Murmur3Exec<varchar_t>(input, [](const varchar_t &value) {
		auto text = value.view();
		return Murmur3(reinterpret_cast<const uint8_t *>(text.data()), text.size());
	});
}

} // namespace

void RegisterMurmur3(Extension &extension, Factory &factory) {
	struct Overload {
		const char *type;
		ScalarFunction::ExecCallback exec;
	};
	const Overload overloads[] = {
	    {"BIGINT", Murmur3Integer}, {"BOOLEAN", Murmur3Boolean}, {"DOUBLE", Murmur3Double}, {"VARCHAR", Murmur3Text}};
	for (auto &overload : overloads) {
		auto function = ScalarFunction::Create(factory);
		function.SetName("murmur3_32");
		function.WithSignature([&](FunctionSignature &signature) {
			signature.AddParameter("value", factory.ParseType(overload.type));
			signature.SetReturnType(factory.ParseType("INTEGER"));
		});
		function.SetExecCallback(overload.exec);
		extension.Register(function);
	}
}

//! Whether values equal to this one can hash to other buckets, as for NaNs and for zeros inside nested values
static bool EqualsValuesInOtherBuckets(const Value &value, bool nested) {
	if (value.IsNull()) {
		return false;
	}
	auto id = value.GetLogicalType().GetTypeId();
	if (id == LogicalTypeId::FLOAT || id == LogicalTypeId::DOUBLE) {
		auto number = value.Get<double>();
		return std::isnan(number) || (nested && number == 0);
	}
	for (idx_t i = 0; i < value.GetChildCount(); i++) {
		if (EqualsValuesInOtherBuckets(value.GetChild(i), true)) {
			return true;
		}
	}
	return false;
}

std::optional<std::string> BucketPartitionValue(Factory &factory, const DLColumn &column, idx_t bucket_count,
                                                const Value &value) {
	if (value.IsNull() || bucket_count == 0) {
		return std::nullopt;
	}
	auto &type = column.type;
	std::optional<Value> cast;
	try {
		cast = value.Cast(factory, factory.ParseType(column.DuckDBType()));
	} catch (std::exception &) {
		return std::nullopt;
	}
	if (cast->IsNull() || EqualsValuesInOtherBuckets(*cast, false)) {
		return std::nullopt;
	}
	// the hash of the value murmur3_32 hashes, as PartitionKeyExpression gives it
	int32_t hash;
	if (type == "int8" || type == "int16" || type == "int32" || type == "int64") {
		hash = HashValue<int64_t>(cast->Get<int64_t>());
	} else if (type == "boolean") {
		hash = HashValue<int64_t>(cast->Get<bool>() ? 1 : 0);
	} else if (type == "float32" || type == "float64") {
		auto number = cast->Get<double>();
		hash = HashValue<double>(number == 0.0 ? 0.0 : number);
	} else if (type == "varchar") {
		auto text = cast->Get<varchar_t>().view();
		hash = Murmur3(reinterpret_cast<const uint8_t *>(text.data()), text.size());
	} else if (type == "date") {
		hash = HashValue<int64_t>(cast->Get<date_t>().days);
	} else if (type == "timestamp") {
		hash = HashValue<int64_t>(cast->Get<timestamp_t>().micros);
	} else if (type == "timestamptz") {
		hash = HashValue<int64_t>(cast->Get<timestamp_tz_t>().micros);
	} else if (type == "time") {
		hash = HashValue<int64_t>(cast->Get<dtime_t>().micros);
	} else if (type == "timestamp_ns") {
		hash = HashValue<int64_t>(cast->Get<timestamp_ns_t>().nanos);
	} else if (type == "timestamp_ms") {
		hash = HashValue<int64_t>(cast->Get<timestamp_ms_t>().millis);
	} else if (type == "timestamp_s") {
		hash = HashValue<int64_t>(cast->Get<timestamp_s_t>().seconds);
	} else if (type.rfind("decimal(", 0) == 0 && std::stoi(type.substr(8)) <= 18) {
		// the unscaled value: the text without its decimal point
		auto text = cast->ToText();
		text.erase(std::remove(text.begin(), text.end(), '.'), text.end());
		try {
			hash = HashValue<int64_t>(std::stoll(text));
		} catch (std::exception &) {
			return std::nullopt;
		}
	} else if (type.find("tz") == std::string::npos) {
		// its text, as a nested value hashes it; the text of a type with a time zone depends on the session
		auto text = cast->ToText();
		hash = Murmur3(reinterpret_cast<const uint8_t *>(text.data()), text.size());
	} else {
		return std::nullopt;
	}
	return std::to_string((static_cast<int64_t>(hash) & 2147483647) % static_cast<int64_t>(bucket_count));
}

//! The SQL of the value a partition key has for a row, over the column
std::string PartitionKeyExpression(const DLPartitionField &field, const DLColumn &column) {
	auto ref = SQLIdentifier(column.name);
	if (field.transform == "identity") {
		return ref;
	}
	auto name = TransformName(field.transform);
	if (name.rfind("epoch_", 0) == 0) {
		// Iceberg counts the units since 1970 of the UTC instant, with nanoseconds floored to microseconds
		auto &type = column.type;
		auto value = ref;
		if (type == "timestamp_ns" || type == "timestamptz_ns") {
			value = "make_timestamp((epoch_ns(" + ref + ") - ((epoch_ns(" + ref + ") % 1000 + 1000) % 1000)) // 1000)";
		} else if (type == "timestamptz") {
			value = "make_timestamp(epoch_us(" + ref + "))";
		}
		return "date_diff('" + name.substr(6) + "', DATE '1970-01-01', " + value + ")";
	}
	if (name != "bucket") {
		return name + "(" + ref + ")";
	}
	auto count = field.transform.substr(7, field.transform.size() - 8);
	// the value murmur3_32 hashes, as the original hashes the physical value
	auto &type = column.type;
	std::string hashed;
	if (type == "int8" || type == "int16" || type == "int32" || type == "int64" || type == "boolean" ||
	    type == "float32" || type == "float64" || type == "varchar") {
		hashed = ref;
	} else if (type == "date") {
		hashed = "(" + ref + " - DATE '1970-01-01')::BIGINT";
	} else if (type == "timestamp" || type == "timestamptz" || type == "time") {
		hashed = "epoch_us(" + ref + ")";
	} else if (type == "timestamp_ns") {
		hashed = "epoch_ns(" + ref + ")";
	} else if (type == "timestamp_ms") {
		hashed = "epoch_ms(" + ref + ")";
	} else if (type == "timestamp_s") {
		hashed = "epoch(" + ref + ")::BIGINT";
	} else if (type.rfind("decimal(", 0) == 0 && std::stoi(type.substr(8)) <= 18) {
		hashed = "replace(" + ref + "::VARCHAR, '.', '')::BIGINT";
	} else {
		hashed = ref + "::VARCHAR";
	}
	return "(murmur3_32(" + hashed + ") & 2147483647) % " + count;
}

} // namespace ducklake_v2
