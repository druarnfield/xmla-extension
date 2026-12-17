//===----------------------------------------------------------------------===//
// Parse an XMLA response into rows, and surface a SOAP fault as one.
//
// Values stay STRINGS. Interpreting them is the DuckDB type mapping's business
// one layer up; doing it here would put a type system in the protocol layer.
//
// This is a scanner, not a general XML parser. It answers two questions - "what
// rows are in here" and "is this a fault" - and it consumes bytes from a remote
// peer, so it is written to terminate and stay in bounds on any input rather
// than to be complete. It is a fuzz target (T-063).
//===----------------------------------------------------------------------===//
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace xmla {

//! One column's value in one row.
struct Cell {
	//! Index into the owning Rowset's or parser's column list.
	uint32_t column = 0;
	std::string value;
};

struct Rowset {
	//! Column names. When the response carries a schema block the columns it
	//! declares come first, in the server's order, whether or not any row has a
	//! value for them; anything else follows in first-seen order. XMLA omits null
	//! columns from a row, so no single row need carry the full list.
	std::vector<std::string> columns;

	//! One entry per column: the XSD type the server gave it, without a prefix
	//! ("string", "double", "long", "dateTime" ...), or empty when it gave none.
	//! See RowStreamParser::column_types.
	std::vector<std::string> column_types;

	//! One entry per column: whether its type was DECLARED by the response's
	//! schema block (true) or taken from what its cells said (false). A caller
	//! that must fix a type before it has seen every row can trust the first
	//! kind and not the second.
	std::vector<bool> column_declared;

	//! Every present value, in row-major order, each tagged with its column.
	//!
	//! This replaced a std::map<std::string, std::string> per row. A row is
	//! SPARSE - XMLA omits a null column entirely - so a dense rows x columns
	//! array would need a validity mask beside it, and the map paid for a
	//! red-black node and a duplicated column NAME for every value in every row.
	//! Tagged cells carry absence for free and cost one uint32 per value. On the
	//! DBSCHEMA_COLUMNS response of a modest model - 1366 rows of ~30 columns -
	//! that is 40k string keys not allocated.
	std::vector<Cell> cells;

	//! Row i occupies cells[row_starts[i] .. row_starts[i + 1]).
	//!
	//! Always carries a leading 0, so it is never empty and size() needs no
	//! special case.
	std::vector<uint32_t> row_starts = {0};

	//! Returned by ColumnIndex for a name that is not in `columns`.
	static const size_t NO_COLUMN = static_cast<size_t>(-1);

	size_t size() const {
		return row_starts.size() - 1;
	}
	bool empty() const {
		return size() == 0;
	}

	//! Index of a column by name, or NO_COLUMN.
	//!
	//! Linear. A rowset has tens of columns, not thousands, and the scan path
	//! resolves an index ONCE per query rather than once per row - which is the
	//! whole reason the per-row map went away.
	size_t ColumnIndex(const std::string &name) const;

	//! A borrowed view of one row's cells. Cheap to copy; does not own anything.
	class RowView {
	public:
		RowView(const Cell *begin, const Cell *end, const std::vector<std::string> *columns)
			: begin_(begin), end_(end), columns_(columns) {}

		const Cell *begin() const {
			return begin_;
		}
		const Cell *end() const {
			return end_;
		}
		size_t size() const {
			return static_cast<size_t>(end_ - begin_);
		}

		//! nullptr when the column is not present IN THIS ROW, which is distinct
		//! from present-and-empty: XMLA sends `<D/>` for the empty string and
		//! omits the element entirely for null.
		const std::string *Find(const std::string &name) const;
		//! The same, by column index - for a caller that resolved the index once.
		const std::string *FindIndex(size_t column) const;
		//! Throws std::out_of_range when absent, like std::map::at.
		const std::string &At(const std::string &name) const;
		bool Has(const std::string &name) const {
			return Find(name) != nullptr;
		}

	private:
		const Cell *begin_;
		const Cell *end_;
		const std::vector<std::string> *columns_;
	};

	//! Row `i`. Out of range yields an empty view rather than undefined
	//! behaviour: these indices are derived from a peer's byte stream.
	RowView Row(size_t i) const;

	//! Append one row's cells. The cells' column indices must already refer to
	//! `columns`.
	void AppendRow(std::vector<Cell> &&row);
};

struct Fault {
	bool present = false;
	std::string code;
	std::string message;
};

//! A resumable, row-at-a-time scanner over a rowset document.
//!
//! Bytes go in through Append as they arrive; whole rows come out through Next.
//! Nothing waits for the end of the document, which is what lets a scan stop
//! reading a fact table after the rows it was asked for (T-042).
//!
//! ParseRowset is implemented ON THIS rather than beside it. Two scanners over
//! the same grammar would drift, and this one is a fuzz target: keeping a single
//! implementation means every existing rowset test also covers the streaming
//! path, and a divergence is a test failure rather than a difference only the
//! streaming caller sees.
class RowStreamParser {
public:
	void Append(const char *data, size_t size);
	void Append(const std::string &chunk) {
		Append(chunk.data(), chunk.size());
	}

	//! No more bytes will arrive. Next() then drains what is buffered.
	void Finish() {
		finished_ = true;
	}

	//! Pull the next complete row into `out`.
	//!
	//! False means "not yet" before Finish() and "no more" after it. The caller
	//! distinguishes them; this class does not guess.
	bool Next(std::vector<Cell> &out);

	//! The column union discovered SO FAR. It grows as rows arrive, because a
	//! column that is null in every row up to here has not been seen yet.
	const std::vector<std::string> &columns() const {
		return columns_;
	}

	//! The XSD type of each column so far, parallel to columns().
	//!
	//! A type DECLARED in the response's schema block wins. A column the schema
	//! leaves untyped - an MDX measure - takes the xsi:type its cells carry; when
	//! cells disagree the type widens (integers to "long", numbers to "double")
	//! and anything else falls back to "string". Empty means the server said
	//! nothing at all. Like columns(), this is only final after the last row.
	std::vector<std::string> column_types() const;
	//! Whether each column's type came from the schema block.
	std::vector<bool> column_declared() const;

	//! Bytes the parser is still holding.
	//!
	//! What it RETAINS, not what it has yet to look at — the two differ, and the
	//! difference is the whole point. While a value's text is still arriving the
	//! scanner's position runs to the end of the buffer (there is no further
	//! markup to find), so "unconsumed" reads as ZERO while every byte from that
	//! value's start onwards has to be kept and memory grows without limit.
	//! `buffer_.size() - pos_` was the first definition and it made the cap
	//! built on it fire never. A caller feeding from a socket bounds THIS.
	size_t buffered() const {
		return buffer_.size();
	}

private:
	uint32_t ColumnFor(const std::string &name);
	void SetCell(uint32_t column, std::string value);
	void Compact();
	void DeclareColumn(size_t attrs_begin, size_t attrs_end);
	void ObserveType(uint32_t column, size_t attrs_begin, size_t attrs_end);

	struct ColumnType {
		std::string declared;
		std::string observed;
	};

	std::string buffer_;
	size_t pos_ = 0;
	bool finished_ = false;

	// Scanner state, carried across Append/Next calls.
	int depth_ = 0;
	int row_depth_ = -1;
	// Depth of the open <complexType name="row"> of the schema block, or -1.
	int schema_depth_ = -1;
	std::string pending_field_;
	size_t pending_from_ = 0;

	std::vector<std::string> columns_;
	std::vector<ColumnType> types_;
	std::vector<Cell> row_;
};

//! Short, readable names for a result's columns.
//!
//! A flattened MDX result names a column `[Dim].[Hierarchy].[Level].[MEMBER_CAPTION]`
//! and a measure `[Measures].[Name]`; DAX names one `Table[Column]`. This returns
//! `Level`, `Name` and `Column`. Another member property keeps its name as a
//! suffix (`Level_UNIQUE_NAME`). Names that would collide - compared without
//! case, as SQL identifiers are - are qualified with the segments in front
//! (`Dim_Level`, `Table_Column`), and a number is appended if that is still not
//! enough. A name in none of these shapes is returned unchanged. Pure: names
//! in, names out, same length and order.
std::vector<std::string> ShortColumnNames(const std::vector<std::string> &full);

//! Map the column names a response actually carries onto the columns a caller
//! asked for.
//!
//! This lives in the protocol layer, with no DuckDB in sight, for one reason:
//! the equivalent logic has been written wrong TWICE in the scan and both times
//! the symptom was a column of NULL rather than an error. It was unreachable
//! from the hermetic suite while it sat in the extension's translation unit, so
//! the only thing exercising it was a live probe that does not run in CI. It is
//! pure — names in, positions out — so there was never a reason for it to be
//! there.
//!
//! Three name forms are accepted for each requested column, because which one
//! comes back depends on the query that produced the rowset:
//!
//!   `Colour`             a DISCOVER or DBSCHEMA rowset carries bare names
//!   `DimProduct[Colour]` `EVALUATE 'DimProduct'` qualifies its result columns
//!   `[Colour]`           an aliased DAX projection returns the alias, which
//!                        SSAS encodes as `_x005B_Colour_x005D_`
//!
//! Accepting all three is deliberate. Committing to one and being wrong does not
//! fail loudly; it silently returns nulls.
class ColumnMap {
public:
	//! Returned for a column no caller asked for.
	static const int64_t NO_OUTPUT = -1;

	ColumnMap() = default;

	//! `requested` pairs each column name with the OUTPUT POSITION it feeds.
	//!
	//! The position is explicit, not the index in the list, because the caller's
	//! output positions and its list of names diverge: a scan skips a column id
	//! with no server counterpart (a row id, or the EMPTY placeholder `count(*)`
	//! asks for) and its remaining names compact while its output positions do
	//! not. Deriving the position from list order therefore mapped the first
	//! real column after a skip to output 0 instead of 1 — and the symptom of
	//! that is a requested column arriving all NULL with no error, which is the
	//! exact failure this class was extracted to make testable.
	ColumnMap(const std::string &table, const std::vector<std::pair<std::string, int64_t>> &requested);

	//! Extend the mapping to cover every name in `discovered`.
	//!
	//! Cheap to call per row, and it MUST be: a rowset's column list grows as
	//! rows arrive, because a column that is null in every row so far has not
	//! been seen yet. Resolving once against the first row is the bug this
	//! class exists to make testable.
	void Extend(const std::vector<std::string> &discovered);

	//! Output position for the discovered column at `index`, or NO_OUTPUT.
	int64_t OutputFor(size_t index) const {
		return index < mapping_.size() ? mapping_[index] : NO_OUTPUT;
	}

	//! How many discovered columns have been mapped so far.
	size_t size() const {
		return mapping_.size();
	}

private:
	std::map<std::string, int64_t> keys_;
	std::vector<int64_t> mapping_;
};

//! Parse a complete XMLA rowset response. Matches on LOCAL element names, so the
//! default `...:rowset` namespace needs no special handling.
Rowset ParseRowset(const std::string &text);

//! Add the rows of `from` to `into`. Columns are matched by name; one `into`
//! does not have is appended. Where both give a column a type and they differ,
//! the type widens as it does between cells of one response.
void AppendRowset(Rowset &into, Rowset &&from);

//! What a response looks like, with no value in it: everything before the first
//! <row> (the envelope and any schema block), then that row's tags - names and
//! attributes - with their text removed. For diagnostics; see XMLA_DEBUG_SHAPE.
//! Each part is cut at 256 KiB.
std::string DescribeResponseShape(const std::string &text);

//! Return the SOAP fault carried by a response, if any.
Fault FindFault(const std::string &text);

//! Pull one element's text out of a document by local name. Used for SessionId
//! and for the handshake's security token.
bool FindElementText(const std::string &text, const std::string &local_name, std::string &out);

//! Whether an element with this local name appears at all.
//!
//! Distinct from FindElementText, which wants an element's TEXT and therefore
//! skips close and SELF-CLOSING tags. For "is this shape present?" the
//! self-closing form counts: an mddataset whose cells are all null has an empty
//! <CellData>, which a serializer is free to write as <CellData/>, and a
//! detector built on FindElementText was blind to exactly that.
bool HasElement(const std::string &text, const std::string &local_name);

//! Pull an attribute value off the first element with the given local name.
bool FindAttribute(const std::string &text, const std::string &local_name, const std::string &attribute,
				   std::string &out);

}  // namespace xmla
