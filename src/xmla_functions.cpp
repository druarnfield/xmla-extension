#include "xmla_functions.hpp"

#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "xmla/chunking.hpp"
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
	//! The type of each output column. All VARCHAR with types := 'text'.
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
	bool server_types = true;
	bool short_names = true;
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
			if (value == "text") {
				shape.server_types = false;
			} else if (value != "server") {
				throw BinderException("xmla: types must be 'text' or 'server', not '%s'", value);
			}
		} else {
			if (value == "full") {
				shape.short_names = false;
			} else if (value != "short") {
				throw BinderException("xmla: names must be 'full' or 'short', not '%s'", value);
			}
		}
	}
	return shape;
}

//! The chunk arguments of one xmla_execute call.
struct XmlaChunking {
	bool enabled = false;
	xmla::chunking::ChunkColumn column;
	//! True when the caller gave chunk_values; false means discover them.
	bool has_values = false;
	std::vector<std::string> values;
	xmla::chunking::LiteralKind kind = xmla::chunking::LiteralKind::TEXT;
	std::string from;
	std::string to;
	idx_t size = 1;
	idx_t parallel = 1;
};

//! How a value of this SQL type is written into a query.
xmla::chunking::LiteralKind KindForType(const LogicalType &type) {
	if (type.IsNumeric()) {
		return xmla::chunking::LiteralKind::NUMBER;
	}
	switch (type.id()) {
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP_NS:
		return xmla::chunking::LiteralKind::DATE;
	default:
		return xmla::chunking::LiteralKind::TEXT;
	}
}

//! How a value of this server type is written into a query.
xmla::chunking::LiteralKind KindForXsd(const std::string &xsd) {
	if (xsd == "dateTime" || xsd == "date") {
		return xmla::chunking::LiteralKind::DATE;
	}
	static const char *const kNumbers[] = {"byte", "short", "int", "long", "integer", "unsignedByte",
										   "unsignedShort", "unsignedInt", "unsignedLong", "double", "float",
										   "decimal"};
	for (const auto *number : kNumbers) {
		if (xsd == number) {
			return xmla::chunking::LiteralKind::NUMBER;
		}
	}
	return xmla::chunking::LiteralKind::TEXT;
}

//! timeout_after, in seconds, or 0 when it was not given.
double TimeoutAfterFrom(TableFunctionBindInput &input) {
	for (const auto &named : input.named_parameters) {
		if (named.second.IsNull() || StringUtil::Lower(named.first.GetIdentifierName()) != "timeout_after") {
			continue;
		}
		const auto seconds = named.second.GetValue<double>();
		if (!(seconds > 0)) {
			throw BinderException("xmla: timeout_after must be a number of seconds above 0");
		}
		return seconds;
	}
	return 0;
}

XmlaChunking ChunkingFrom(TableFunctionBindInput &input) {
	XmlaChunking chunking;
	bool any_other = false;
	for (const auto &named : input.named_parameters) {
		if (named.second.IsNull()) {
			continue;
		}
		const auto key = StringUtil::Lower(named.first.GetIdentifierName());
		if (key == "chunk_column") {
			chunking.enabled = true;
			try {
				chunking.column = xmla::chunking::ParseChunkColumn(StringValue::Get(named.second));
			} catch (const xmla::XmlaError &error) {
				throw BinderException("xmla: %s", error.what());
			}
		} else if (key == "chunk_values") {
			any_other = true;
			if (named.second.type().id() != LogicalTypeId::LIST) {
				throw BinderException("xmla: chunk_values must be a list, such as ['202601', '202602']");
			}
			chunking.has_values = true;
			chunking.kind = KindForType(ListType::GetChildType(named.second.type()));
			for (const auto &child : ListValue::GetChildren(named.second)) {
				if (child.IsNull()) {
					throw BinderException("xmla: chunk_values must not contain NULL");
				}
				chunking.values.push_back(child.ToString());
			}
			if (chunking.values.empty()) {
				throw BinderException("xmla: chunk_values is empty; leave it out to discover the values");
			}
		} else if (key == "chunk_from") {
			any_other = true;
			chunking.from = StringValue::Get(named.second);
		} else if (key == "chunk_to") {
			any_other = true;
			chunking.to = StringValue::Get(named.second);
		} else if (key == "chunk_size") {
			any_other = true;
			const auto size = named.second.GetValue<int64_t>();
			if (size < 1) {
				throw BinderException("xmla: chunk_size must be 1 or more");
			}
			chunking.size = NumericCast<idx_t>(size);
		} else if (key == "chunk_parallel") {
			any_other = true;
			const auto parallel = named.second.GetValue<int64_t>();
			if (parallel < 1 || parallel > 16) {
				throw BinderException("xmla: chunk_parallel must be between 1 and 16");
			}
			chunking.parallel = NumericCast<idx_t>(parallel);
		}
	}
	if (!chunking.enabled && any_other) {
		throw BinderException("xmla: chunk_values, chunk_from, chunk_to, chunk_size and chunk_parallel need chunk_column");
	}
	if (chunking.has_values && (!chunking.from.empty() || !chunking.to.empty())) {
		throw BinderException("xmla: chunk_from and chunk_to apply to discovered values; with chunk_values, "
							  "list only the values you want");
	}
	return chunking;
}

//! The values to chunk on when the caller gave none: every value the column
//! has, within the bounds. Sets chunking.values and chunking.kind.
void DiscoverChunkValues(xmla::Session &session, const std::string &catalog, XmlaChunking &chunking) {
	std::vector<std::string> found;
	if (chunking.column.language == xmla::chunking::Language::DAX) {
		const auto rowset = session.Execute(xmla::chunking::DiscoveryStatement(chunking.column), catalog);
		chunking.kind = rowset.column_types.empty() ? xmla::chunking::LiteralKind::TEXT
													: KindForXsd(rowset.column_types[0]);
		for (const auto &cell : rowset.cells) {
			if (cell.column == 0) {
				std::string value = cell.value;
				if (chunking.kind == xmla::chunking::LiteralKind::DATE && value.size() > 10 && value[10] == 'T') {
					value[10] = ' ';
				}
				found.push_back(value);
			}
		}
	} else {
		std::map<std::string, std::string> restrictions;
		restrictions["HIERARCHY_UNIQUE_NAME"] = chunking.column.Reference();
		const auto rowset = session.Discover("MDSCHEMA_MEMBERS", restrictions, catalog);
		chunking.kind = xmla::chunking::LiteralKind::TEXT;
		for (idx_t i = 0; i < rowset.size(); i++) {
			const auto row = rowset.Row(i);
			const auto *type = row.Find("MEMBER_TYPE");
			const auto *member_key = row.Find("MEMBER_KEY");
			// MEMBER_TYPE 1 is a regular member; 2 is the All member.
			if (type && *type == "1" && member_key) {
				found.push_back(*member_key);
			}
		}
	}
	chunking.values = xmla::chunking::SortAndBound(found, chunking.from, chunking.to);
	if (chunking.values.empty()) {
		throw InvalidInputException("xmla: found no values of %s between '%s' and '%s' to chunk on",
									chunking.column.Reference(), chunking.from, chunking.to);
	}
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
//! By default each column has the type the response itself gives it
//! (xmla::RowStreamParser::column_types) - never a guess from the values - and
//! a short name (xmla::ShortColumnNames). types := 'text' makes every column
//! VARCHAR; names := 'full' keeps the server's names.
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
	auto chunking = ChunkingFrom(input);
	const double timeout_after = TimeoutAfterFrom(input);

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
		if (chunking.enabled && xmla::chunking::LanguageOf(statement) != chunking.column.language) {
			// BuildChunkStatement would say the same after connecting; say it now.
			xmla::chunking::BuildChunkStatement(statement, chunking.column, chunking.kind, {});
		}
	} catch (const xmla::XmlaError &error) {
		throw BinderException("xmla: %s", error.what());
	}

	try {
		auto open = SessionFactory(context, params);
		auto session = open();
		session->SetQueryTimeout(timeout_after);
		// Read-only by VALIDATION, not by construction: XMLA's <Statement>
		// carries the whole command surface. Session::Execute checks again — the
		// guard belongs with the envelope, and this layer must not be the only
		// thing standing between a caller and a writeback. Neither check is
		// sufficient on its own: grant the account read-only permissions.
		if (!chunking.enabled) {
			result->rowset = session->Execute(statement, params.catalog);
		} else {
			if (!chunking.has_values) {
				DiscoverChunkValues(*session, params.catalog, chunking);
			}
			xmla::chunking::ChunkRun run;
			run.reopen = open;
			// Runs on worker threads, so it only reads the flag.
			run.before_chunk = [&context]() {
				if (context.IsInterrupted()) {
					throw InterruptException();
				}
			};
			run.no_retry_after_seconds = params.timeout_seconds;
			run.timeout_after_seconds = timeout_after;
			run.parallel = chunking.parallel;
			result->rowset = xmla::chunking::ExecuteChunked(
				session, statement, params.catalog, chunking.column, chunking.kind,
				xmla::chunking::GroupValues(chunking.values, chunking.size), run);
		}
		// A session closed at the time limit is not replaced unless there was
		// more for it to do.
		if (session) {
			session->Close();
		}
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
				"Pass types := 'text' to read every column as text.",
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
		.AddKeywordOnly("names", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("chunk_column", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("chunk_values", LogicalType::ANY, Value(LogicalType::SQLNULL))
		.AddKeywordOnly("chunk_from", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("chunk_to", LogicalType::VARCHAR, Value(LogicalType::VARCHAR))
		.AddKeywordOnly("chunk_size", LogicalType::BIGINT, Value(LogicalType::BIGINT))
		.AddKeywordOnly("chunk_parallel", LogicalType::BIGINT, Value(LogicalType::BIGINT))
		.AddKeywordOnly("timeout_after", LogicalType::DOUBLE, Value(LogicalType::DOUBLE));
	loader.RegisterFunction(execute);
}

}  // namespace duckdb
