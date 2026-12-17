#include "xmla_functions.hpp"

#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "xmla/envelopes.hpp"
#include "xmla/errors.hpp"
#include "xmla_connection.hpp"

namespace duckdb {

namespace {

//! One request's worth of state: the rows, already fetched.
//!
//! These two functions materialise the whole rowset ON PURPOSE, where the table
//! scan (catalog/xmla_table_entry.cpp) streams through a RowCursor. The reason
//! is the return shape: both bind their column list from the rowset's column
//! UNION, and the union is not known until the last row has been seen — XMLA
//! omits a null column from a row entirely, so a column that is null everywhere
//! but the final row appears only there. A streaming bind would have to guess a
//! schema, and guessing it from the first row is precisely the bug that made a
//! whole scan return NULL, twice.
//!
//! The scan does not have that problem because it knows its columns from the
//! catalog before it asks for anything.
struct XmlaBindData : public TableFunctionData {
	xmla::Rowset rowset;
	//! The type of each output column. All VARCHAR unless types := 'server'.
	vector<LogicalType> types;
	//! Whether any column is something other than VARCHAR.
	bool typed = false;
};

struct XmlaGlobalState : public GlobalTableFunctionState {
	idx_t offset = 0;
	//! Text staging for a typed scan: values land here and are cast across.
	DataChunk text;
	bool text_ready = false;
};

//! How the caller asked for the result to be shaped.
struct XmlaShape {
	bool server_types = false;
	bool short_names = false;
};

XmlaShape ShapeFrom(TableFunctionBindInput &input) {
	XmlaShape shape;
	for (const auto &named : input.named_parameters) {
		if (named.second.IsNull()) {
			continue;
		}
		const auto key = StringUtil::Lower(named.first.GetIdentifierName());
		if (key != "types" && key != "names") {
			continue;
		}
		const auto value = StringUtil::Lower(StringValue::Get(named.second));
		if (key == "types") {
			if (value == "server") {
				shape.server_types = true;
			} else if (value != "text") {
				throw BinderException("xmla: types must be 'text' or 'server', not '%s'", value);
			}
		} else {
			if (value == "short") {
				shape.short_names = true;
			} else if (value != "full") {
				throw BinderException("xmla: names must be 'full' or 'short', not '%s'", value);
			}
		}
	}
	return shape;
}

//! The DuckDB type for an XSD type name as the server reports it. Anything not
//! listed - including "no type given" - stays text.
LogicalType TypeForXsd(const std::string &xsd) {
	if (xsd == "boolean") {
		return LogicalType::BOOLEAN;
	}
	if (xsd == "byte") {
		return LogicalType::TINYINT;
	}
	if (xsd == "short") {
		return LogicalType::SMALLINT;
	}
	if (xsd == "int") {
		return LogicalType::INTEGER;
	}
	if (xsd == "long") {
		return LogicalType::BIGINT;
	}
	if (xsd == "integer") {
		return LogicalType::HUGEINT;
	}
	if (xsd == "unsignedByte") {
		return LogicalType::UTINYINT;
	}
	if (xsd == "unsignedShort") {
		return LogicalType::USMALLINT;
	}
	if (xsd == "unsignedInt") {
		return LogicalType::UINTEGER;
	}
	if (xsd == "unsignedLong") {
		return LogicalType::UBIGINT;
	}
	if (xsd == "double") {
		return LogicalType::DOUBLE;
	}
	if (xsd == "float") {
		return LogicalType::FLOAT;
	}
	if (xsd == "decimal") {
		return LogicalType::DECIMAL(38, 10);
	}
	if (xsd == "dateTime") {
		return LogicalType::TIMESTAMP;
	}
	if (xsd == "date") {
		return LogicalType::DATE;
	}
	if (xsd == "time") {
		return LogicalType::TIME;
	}
	if (xsd == "uuid") {
		return LogicalType::UUID;
	}
	return LogicalType::VARCHAR;
}

//! Columns come from the rowset's own column list: the server's declared
//! order when the response carries a schema block, first-seen order otherwise.
//!
//! All VARCHAR and named exactly as the server names them unless the caller
//! asks otherwise. types := 'server' uses the type the response itself gives
//! each column (xmla::RowStreamParser::column_types) - never a guess from the
//! values. names := 'short' applies xmla::ShortColumnNames.
void DescribeRowset(XmlaBindData &bind, const XmlaShape &shape, vector<LogicalType> &types,
					vector<Identifier> &names) {
	const auto &rowset = bind.rowset;
	if (rowset.columns.empty()) {
		// An empty rowset is a MEANINGFUL answer — "no catalogs visible to this
		// account" — so it must produce a valid relation rather than an error.
		// A single column keeps it describable.
		names.emplace_back("result");
		types.emplace_back(LogicalType::VARCHAR);
		bind.types = types;
		return;
	}
	const auto shown = shape.short_names ? xmla::ShortColumnNames(rowset.columns) : rowset.columns;
	for (idx_t i = 0; i < rowset.columns.size(); i++) {
		// Identifier from a runtime string is EXPLICIT by design in v2.0: it
		// carries case-insensitive semantics, so promoting a server-supplied
		// column name has to be a deliberate choice. It is: XMLA rowset column
		// names are SQL identifiers.
		names.push_back(Identifier(shown[i]));
		LogicalType type = LogicalType::VARCHAR;
		if (shape.server_types && i < rowset.column_types.size()) {
			type = TypeForXsd(rowset.column_types[i]);
		}
		if (type != LogicalType::VARCHAR) {
			bind.typed = true;
		}
		types.push_back(type);
	}
	bind.types = types;
}

XmlaConnectionParams ParamsFrom(TableFunctionBindInput &input) {
	auto params = XmlaConnectionParams::FromString(StringValue::Get(input.inputs[0]));
	for (const auto &named : input.named_parameters) {
		if (named.second.IsNull()) {
			continue;
		}
		const auto key = StringUtil::Lower(named.first.GetIdentifierName());
		if (key == "catalog") {
			params.catalog = StringValue::Get(named.second);
		} else if (key == "secret") {
			params.secret_name = StringValue::Get(named.second);
		}
	}
	return params;
}

unique_ptr<FunctionData> DiscoverBind(ClientContext &context, TableFunctionBindInput &input,
									  vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<XmlaBindData>();
	auto params = ParamsFrom(input);
	const auto shape = ShapeFrom(input);
	const auto request_type = StringValue::Get(input.inputs[1]);

	std::map<std::string, std::string> restrictions;
	for (const auto &named : input.named_parameters) {
		// Identifier compares case-insensitively, which is what we want here.
		if (!(named.first == Identifier("restrictions")) || named.second.IsNull()) {
			continue;
		}
		// A MAP, so the names are data rather than SQL text. envelopes validates
		// each name against the XMLA rowset column shape and REJECTS anything
		// else — an element name cannot be made safe by escaping.
		const auto &keys = MapValue::GetChildren(named.second);
		for (const auto &entry : keys) {
			const auto &kv = StructValue::GetChildren(entry);
			restrictions[StringValue::Get(kv[0])] = StringValue::Get(kv[1]);
		}
	}

	try {
		auto session = OpenSession(context, params);
		result->rowset = session->Discover(request_type, restrictions, params.catalog);
		session->Close();
	} catch (const xmla::XmlaError &error) {
		RethrowXmlaError(error);
	}

	DescribeRowset(*result, shape, return_types, names);
	return std::move(result);
}

unique_ptr<FunctionData> ExecuteBind(ClientContext &context, TableFunctionBindInput &input,
									 vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<XmlaBindData>();
	auto params = ParamsFrom(input);
	const auto shape = ShapeFrom(input);
	const auto statement = StringValue::Get(input.inputs[1]);

	// The read-only guard runs BEFORE any connection is opened.
	//
	// It used to run inside Session::Execute, which is after the socket, the
	// handshake and the sealing context — so `UPDATE CUBE ...` against an
	// unreachable host reported a connection failure, and against a reachable one
	// spent a full authenticated round trip to reach a verdict that depends on
	// nothing but the string. It is also a BinderException rather than an
	// IOException, because whether a statement is a query is a static property of
	// the query, not an I/O outcome.
	try {
		xmla::envelopes::RejectIfMutating(statement);
	} catch (const xmla::XmlaError &error) {
		throw BinderException("xmla: %s", error.what());
	}

	try {
		auto session = OpenSession(context, params);
		// Read-only by VALIDATION, not by construction: XMLA's <Statement>
		// carries the whole command surface. Session::Execute checks again — the
		// guard belongs with the envelope, and this layer must not be the only
		// thing standing between a caller and a writeback. Neither check is
		// sufficient on its own: grant the account read-only permissions.
		result->rowset = session->Execute(statement, params.catalog);
		session->Close();
	} catch (const xmla::XmlaError &error) {
		RethrowXmlaError(error);
	}

	DescribeRowset(*result, shape, return_types, names);
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> InitGlobal(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<XmlaGlobalState>();
}

//! Write `count` rows starting at `offset` into VARCHAR vectors, one per
//! rowset column.
void FillText(const xmla::Rowset &rowset, idx_t offset, idx_t count, DataChunk &target) {
	// A cell carries its own column INDEX, and DescribeRowset advertised the
	// columns in exactly rowset.columns order — so a cell's column is already
	// the output column and there is no name lookup at all. The map-per-row this
	// replaced hashed a column name once per value.
	const idx_t columns = MinValue<idx_t>(target.ColumnCount(), rowset.columns.size());
	vector<string_t *> vectors(columns, nullptr);
	vector<ValidityMask *> validities(columns, nullptr);
	for (idx_t col = 0; col < columns; col++) {
		vectors[col] = FlatVector::GetDataMutable<string_t>(target.data[col]);
		validities[col] = &FlatVector::ValidityMutable(target.data[col]);
	}

	for (idx_t row = 0; row < count; row++) {
		// Start NULL and fill only what the row carries. XMLA OMITS a null column
		// from a row rather than sending it empty, so absence IS null — distinct
		// from the empty string a self-closing element means.
		for (idx_t col = 0; col < columns; col++) {
			validities[col]->SetInvalid(row);
		}
		const auto cells = rowset.Row(offset + row);
		for (const auto *cell = cells.begin(); cell != cells.end(); ++cell) {
			if (cell->column >= columns) {
				continue;
			}
			const idx_t col = cell->column;
			validities[col]->SetValid(row);
			vectors[col][row] = StringVector::AddString(target.data[col], cell->value.data(), cell->value.size());
		}
	}
}

void Scan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &bind_data = data.bind_data->Cast<XmlaBindData>();
	auto &state = data.global_state->Cast<XmlaGlobalState>();
	const auto &rowset = bind_data.rowset;

	const idx_t remaining = rowset.size() - state.offset;
	const idx_t count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, remaining);
	if (count == 0) {
		output.SetChildCardinality(0);
		return;
	}

	// An empty rowset still describes one column, so it can still be selected
	// from; every value in it is NULL.
	if (rowset.columns.empty()) {
		auto &validity = FlatVector::ValidityMutable(output.data[0]);
		for (idx_t row = 0; row < count; row++) {
			validity.SetInvalid(row);
		}
		state.offset += count;
		output.SetChildCardinality(count);
		return;
	}

	if (!bind_data.typed) {
		FillText(rowset, state.offset, count, output);
		state.offset += count;
		output.SetChildCardinality(count);
		return;
	}

	// Typed: every value arrives as text, so stage the text and let DuckDB's own
	// cast turn it into the column's type. One conversion, the same one a user's
	// CAST would run, and a value that does not fit is an error naming the
	// column rather than a NULL nobody asked for.
	if (!state.text_ready) {
		vector<LogicalType> text_types(bind_data.types.size(), LogicalType::VARCHAR);
		state.text.Initialize(context, text_types);
		state.text_ready = true;
	}
	state.text.Reset();
	FillText(rowset, state.offset, count, state.text);
	state.text.SetChildCardinality(count);

	const idx_t columns = MinValue<idx_t>(output.ColumnCount(), bind_data.types.size());
	for (idx_t col = 0; col < columns; col++) {
		if (bind_data.types[col] == LogicalType::VARCHAR) {
			output.data[col].Reference(state.text.data[col]);
			continue;
		}
		string error;
		if (!VectorOperations::TryCast(context, state.text.data[col], output.data[col], count, &error)) {
			throw ConversionException(
				"xmla: the server reports column \"%s\" as %s but a value in it does not convert: %s. "
				"Use types := 'text' to read every column as text.",
				rowset.columns[col], rowset.column_types[col], error);
		}
	}
	state.offset += count;
	output.SetChildCardinality(count);
}

}  // namespace

void RegisterXmlaFunctions(ExtensionLoader &loader) {
	TableFunction discover("xmla_discover", {LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, DiscoverBind,
						   InitGlobal);
	// A keyword-only parameter without a default is REQUIRED, so each one gets a
	// typed NULL. FillNamedDefaults then puts every one of them into
	// named_parameters on every call, which is why the bind loops above skip
	// NULL rather than reading presence as "the caller passed it".
	const auto map_type = LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR);
	discover.GetSignature()
		.AddKeywordOnly("catalog", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("secret", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("restrictions", map_type, Value(map_type))
		.AddKeywordOnly("types", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("names", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	loader.RegisterFunction(discover);

	TableFunction execute("xmla_execute", {LogicalType::VARCHAR, LogicalType::VARCHAR}, Scan, ExecuteBind, InitGlobal);
	execute.GetSignature()
		.AddKeywordOnly("catalog", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("secret", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("types", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("names", LogicalType::VARCHAR, Value(LogicalType::VARCHAR));
	loader.RegisterFunction(execute);
}

}  // namespace duckdb
