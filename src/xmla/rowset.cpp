#include "xmla/rowset.hpp"

#include "xmla/errors.hpp"

#include <cctype>
#include <cstddef>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>

namespace xmla {

namespace {

//! XML whitespace is exactly these four characters (XML 1.0 §2.3), so this is
//! not merely locale-independence -- it is the correct definition. isspace()
//! follows LC_CTYPE and in some locales accepts more, which would let a byte XML
//! does not treat as whitespace end a tag name here.
bool XmlSpace(char c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

//! Decode the XML name encoding SSAS uses for rowset column names.
//!
//! A character that cannot appear in an XML element name is escaped as
//! `_xHHHH_`, the four-hex-digit code point. `EVALUATE ROW("answer", 42)`
//! therefore comes back as a column literally named `_x005B_answer_x005D_`,
//! which is `[answer]` — unusable as a SQL column name and unrecognisable to
//! whoever wrote the query.
//!
//! Only an exact `_xHHHH_` is decoded. Anything else is left alone, so a column
//! genuinely named `my_x_axis` survives.
std::string DecodeXmlName(const std::string &name) {
	if (name.find("_x") == std::string::npos) {
		return name;  // the overwhelmingly common case
	}
	std::string out;
	out.reserve(name.size());
	size_t i = 0;
	while (i < name.size()) {
		// _xHHHH_ is exactly 7 characters.
		if (name[i] == '_' && i + 6 < name.size() && (name[i + 1] == 'x' || name[i + 1] == 'X') && name[i + 6] == '_') {
			unsigned long cp = 0;
			bool hex = true;
			for (size_t k = i + 2; k < i + 6; k++) {
				const char c = name[k];
				unsigned digit;
				if (c >= '0' && c <= '9') {
					digit = static_cast<unsigned>(c - '0');
				} else if (c >= 'a' && c <= 'f') {
					digit = static_cast<unsigned>(c - 'a' + 10);
				} else if (c >= 'A' && c <= 'F') {
					digit = static_cast<unsigned>(c - 'A' + 10);
				} else {
					hex = false;
					break;
				}
				cp = cp * 16 + digit;
			}
			// Surrogates are not scalar values; leaving the escape intact is
			// better than emitting CESU-8, for the same reason as in
			// DecodeEntities.
			if (hex && cp != 0 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
				if (cp < 0x80) {
					out.push_back(static_cast<char>(cp));
				} else if (cp < 0x800) {
					out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
					out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
				} else {
					out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
					out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
					out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
				}
				i += 7;
				continue;
			}
		}
		out.push_back(name[i++]);
	}
	return out;
}

//! Local name of a possibly-prefixed tag: "urn:x:row" and "r:row" both give "row".
std::string LocalName(const std::string &qname) {
	const size_t colon = qname.rfind(':');
	return colon == std::string::npos ? qname : qname.substr(colon + 1);
}

//! Decode the five predefined entities plus numeric references.
//!
//! An unrecognised or malformed reference is passed through VERBATIM rather than
//! dropped. Dropping it silently changes a value the caller may be comparing
//! against a server-side one; passing it through is visibly wrong instead.
std::string DecodeEntities(const std::string &in) {
	std::string out;
	out.reserve(in.size());
	size_t i = 0;
	while (i < in.size()) {
		if (in[i] != '&') {
			out.push_back(in[i++]);
			continue;
		}
		const size_t semi = in.find(';', i + 1);
		// Bound the search: an unterminated '&' in a large document must not scan
		// to the end of it for every occurrence.
		if (semi == std::string::npos || semi - i > 12) {
			out.push_back(in[i++]);
			continue;
		}
		const std::string ref = in.substr(i + 1, semi - i - 1);
		if (ref == "amp") {
			out.push_back('&');
		} else if (ref == "lt") {
			out.push_back('<');
		} else if (ref == "gt") {
			out.push_back('>');
		} else if (ref == "quot") {
			out.push_back('"');
		} else if (ref == "apos") {
			out.push_back('\'');
		} else if (ref.size() > 1 && ref[0] == '#') {
			unsigned long cp = 0;
			bool ok = false;
			try {
				cp = (ref[1] == 'x' || ref[1] == 'X') ? std::stoul(ref.substr(2), nullptr, 16)
													  : std::stoul(ref.substr(1), nullptr, 10);
				// Surrogates are not Unicode scalar values. Encoding one with the
				// 3-byte branch produces CESU-8, not UTF-8, and DuckDB's VARCHAR
				// requires well-formed UTF-8 — so it would surface as an
				// invalid-UTF-8 error attributed to the wrong layer.
				ok = cp != 0 && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF);
			} catch (...) {
				ok = false;
			}
			if (!ok) {
				out.append(in, i, semi - i + 1);
				i = semi + 1;
				continue;
			}
			// Minimal UTF-8 encode.
			if (cp < 0x80) {
				out.push_back(static_cast<char>(cp));
			} else if (cp < 0x800) {
				out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
				out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
			} else if (cp < 0x10000) {
				out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
				out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
			} else {
				out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
				out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
			}
		} else {
			out.append(in, i, semi - i + 1);
			i = semi + 1;
			continue;
		}
		i = semi + 1;
	}
	return out;
}

struct Tag {
	std::string qname;
	bool is_close = false;
	bool self_closing = false;
	size_t begin = 0;  //!< index of '<'
	size_t end = 0;	   //!< index just past '>'
	size_t attrs_begin = 0;
	size_t attrs_end = 0;
};

//! Find the next tag at or after `from`. Returns false when the buffer holds no
//! complete tag from there on.
//!
//! Comments, CDATA, processing instructions and doctypes are SKIPPED rather than
//! parsed, because each of them can contain '<' and '>' and a scanner that does
//! not know that will read their contents as markup.
//!
//! `resume`, when given, receives how far the skipping got. The streaming parser
//! persists it so a construct already skipped is not skipped again on the next
//! call: without it, a document arriving in n pieces rescans every earlier
//! comment n times, which is quadratic in a peer-supplied length.
bool NextTag(const std::string &s, size_t from, Tag &tag, size_t *resume = nullptr) {
	const auto give_up = [&](size_t reached) {
		if (resume) {
			*resume = reached;
		}
		return false;
	};
	while (true) {
		const size_t lt = s.find('<', from);
		if (lt == std::string::npos) {
			// Nothing markup-ish is pending, so a resuming caller may skip the
			// whole buffer.
			return give_up(s.size());
		}
		if (s.compare(lt, 4, "<!--") == 0) {
			const size_t close = s.find("-->", lt + 4);
			if (close == std::string::npos) {
				// Resume AT the '<': the construct is retried whole once its
				// terminator arrives.
				return give_up(lt);
			}
			from = close + 3;
			continue;
		}
		if (s.compare(lt, 9, "<![CDATA[") == 0) {
			const size_t close = s.find("]]>", lt + 9);
			if (close == std::string::npos) {
				// Resume AT the '<': the construct is retried whole once its
				// terminator arrives.
				return give_up(lt);
			}
			from = close + 3;
			continue;
		}
		if (s.compare(lt, 2, "<?") == 0) {
			const size_t close = s.find("?>", lt + 2);
			if (close == std::string::npos) {
				// Resume AT the '<': the construct is retried whole once its
				// terminator arrives.
				return give_up(lt);
			}
			from = close + 2;
			continue;
		}
		if (s.compare(lt, 2, "<!") == 0) {
			const size_t close = s.find('>', lt + 2);
			if (close == std::string::npos) {
				// Resume AT the '<': the construct is retried whole once its
				// terminator arrives.
				return give_up(lt);
			}
			from = close + 1;
			continue;
		}

		const size_t gt = s.find('>', lt + 1);
		if (gt == std::string::npos) {
			return give_up(lt);
		}
		tag.begin = lt;
		tag.end = gt + 1;
		size_t p = lt + 1;
		tag.is_close = (p < s.size() && s[p] == '/');
		if (tag.is_close) {
			p++;
		}
		const size_t name_start = p;
		while (p < gt && !XmlSpace(s[p]) && s[p] != '/' && s[p] != '>') {
			p++;
		}
		tag.qname = s.substr(name_start, p - name_start);
		tag.attrs_begin = p;
		tag.attrs_end = gt;
		tag.self_closing = (gt > lt + 1 && s[gt - 1] == '/');
		if (tag.qname.empty()) {
			from = gt + 1;
			continue;
		}
		return true;
	}
}

//! Text between `from` and the next '<', entity-decoded.
std::string TextUntilMarkup(const std::string &s, size_t from) {
	const size_t lt = s.find('<', from);
	const size_t end = (lt == std::string::npos) ? s.size() : lt;
	return DecodeEntities(s.substr(from, end - from));
}

//! The value of one attribute among the attributes s[begin, end) of a tag.
//!
//! Walks name="value" pairs in order, so text inside another attribute's value
//! is never mistaken for a name. `by_local` ignores a namespace prefix on the
//! attribute. False when absent or when the attributes are malformed.
bool AttributeIn(const std::string &s, size_t begin, size_t end, const char *name, bool by_local, std::string &out) {
	const size_t name_len = std::strlen(name);
	size_t at = begin;
	while (at < end) {
		while (at < end && XmlSpace(s[at])) {
			at++;
		}
		const size_t name_start = at;
		while (at < end && !XmlSpace(s[at]) && s[at] != '=') {
			at++;
		}
		size_t key_start = name_start;
		const size_t key_end = at;
		while (at < end && XmlSpace(s[at])) {
			at++;
		}
		if (at >= end || s[at] != '=') {
			return false;
		}
		at++;
		while (at < end && XmlSpace(s[at])) {
			at++;
		}
		if (at >= end || (s[at] != '"' && s[at] != '\'')) {
			return false;
		}
		const char quote = s[at];
		const size_t value_start = at + 1;
		const size_t value_end = s.find(quote, value_start);
		if (value_end == std::string::npos || value_end >= end) {
			return false;
		}
		if (by_local) {
			for (size_t i = key_start; i < key_end; i++) {
				if (s[i] == ':') {
					key_start = i + 1;
				}
			}
		}
		if (key_end - key_start == name_len && s.compare(key_start, name_len, name) == 0) {
			out = DecodeEntities(s.substr(value_start, value_end - value_start));
			return true;
		}
		at = value_end + 1;
	}
	return false;
}

//! "xsd:double" -> "double".
std::string StripPrefix(const std::string &qname) {
	const size_t colon = qname.rfind(':');
	return colon == std::string::npos ? qname : qname.substr(colon + 1);
}

bool IsSignedInteger(const std::string &t) {
	return t == "byte" || t == "short" || t == "int" || t == "long";
}

bool IsNumber(const std::string &t) {
	return IsSignedInteger(t) || t == "unsignedByte" || t == "unsignedShort" || t == "unsignedInt" ||
		   t == "unsignedLong" || t == "integer" || t == "double" || t == "float" || t == "decimal";
}

//! The narrowest type that holds values of both.
std::string Widen(const std::string &a, const std::string &b) {
	if (a == b) {
		return a;
	}
	if (IsSignedInteger(a) && IsSignedInteger(b)) {
		return "long";
	}
	if (IsNumber(a) && IsNumber(b)) {
		return "double";
	}
	return "string";
}

}  // namespace

size_t Rowset::ColumnIndex(const std::string &name) const {
	for (size_t i = 0; i < columns.size(); i++) {
		if (columns[i] == name) {
			return i;
		}
	}
	return NO_COLUMN;
}

const std::string *Rowset::RowView::FindIndex(size_t column) const {
	for (const Cell *cell = begin_; cell != end_; ++cell) {
		if (cell->column == column) {
			return &cell->value;
		}
	}
	return nullptr;
}

const std::string *Rowset::RowView::Find(const std::string &name) const {
	if (!columns_) {
		return nullptr;
	}
	for (size_t i = 0; i < columns_->size(); i++) {
		if ((*columns_)[i] == name) {
			return FindIndex(i);
		}
	}
	return nullptr;
}

const std::string &Rowset::RowView::At(const std::string &name) const {
	const std::string *found = Find(name);
	if (!found) {
		// Same contract as std::map::at, which this replaced. A caller reaching
		// for a column that is absent from THIS row has confused "null" with
		// "empty", and the two mean different things in XMLA.
		throw std::out_of_range("xmla: no column '" + name + "' in this row");
	}
	return *found;
}

Rowset::RowView Rowset::Row(size_t i) const {
	// Against the row COUNT, not `i + 1` against the offset array. `i + 1 >=
	// row_starts.size()` overflows: for i == SIZE_MAX it is 0, which is not >= a
	// size that is always at least 1, so the guard passed and row_starts[SIZE_MAX]
	// was read. An out-of-bounds read, in the check written to prevent one.
	if (i >= size()) {
		// These indices come from a peer's byte stream by way of a caller's
		// arithmetic. An empty view is a wrong answer; reading off the end is a
		// crash.
		return RowView(nullptr, nullptr, &columns);
	}
	const Cell *base = cells.data();
	return RowView(base + row_starts[i], base + row_starts[i + 1], &columns);
}

void Rowset::AppendRow(std::vector<Cell> &&row) {
	if (cells.size() + row.size() > UINT32_MAX) {
		// row_starts is uint32 to halve its footprint. MessageStream caps an
		// unparsed message (1 GiB by default), and a cell costs more than one byte, so
		// this is unreachable through the transport - which is exactly why it is
		// checked rather than assumed.
		throw ProtocolError("rowset exceeds the addressable number of cells");
	}
	for (auto &cell : row) {
		cells.push_back(std::move(cell));
	}
	row_starts.push_back(static_cast<uint32_t>(cells.size()));
	row.clear();
}

void RowStreamParser::Append(const char *data, size_t size) {
	buffer_.append(data, size);
}

uint32_t RowStreamParser::ColumnFor(const std::string &name) {
	for (size_t i = 0; i < columns_.size(); i++) {
		if (columns_[i] == name) {
			return static_cast<uint32_t>(i);
		}
	}
	if (columns_.size() >= UINT32_MAX) {
		throw ProtocolError("rowset declares more columns than can be indexed");
	}
	columns_.push_back(name);
	return static_cast<uint32_t>(columns_.size() - 1);
}

void RowStreamParser::SetCell(uint32_t column, std::string value) {
	// LAST WINS on a repeated element within one row, which is what the
	// std::map assignment this replaced did. Silently keeping the first would be
	// a different answer for the same bytes.
	for (auto &cell : row_) {
		if (cell.column == column) {
			cell.value = std::move(value);
			return;
		}
	}
	Cell cell;
	cell.column = column;
	cell.value = std::move(value);
	row_.push_back(std::move(cell));
}

void RowStreamParser::DeclareColumn(size_t attrs_begin, size_t attrs_end) {
	std::string name;
	if (!AttributeIn(buffer_, attrs_begin, attrs_end, "name", false, name) || name.empty()) {
		return;
	}
	// The schema spells a column the way a row's element does, so the same
	// decoding gives the same name and a row's cells land on this column.
	const uint32_t column = ColumnFor(DecodeXmlName(name));
	if (types_.size() <= column) {
		types_.resize(column + 1);
	}
	std::string type;
	if (AttributeIn(buffer_, attrs_begin, attrs_end, "type", false, type)) {
		types_[column].declared = StripPrefix(type);
	}
}

void RowStreamParser::ObserveType(uint32_t column, size_t attrs_begin, size_t attrs_end) {
	if (types_.size() <= column) {
		types_.resize(column + 1);
	}
	ColumnType &type = types_[column];
	if (!type.declared.empty()) {
		return;
	}
	// A cell that names no type in a column the schema left untyped is text as
	// far as anyone can tell, and one such cell makes the whole column text.
	std::string seen;
	if (attrs_begin < attrs_end && AttributeIn(buffer_, attrs_begin, attrs_end, "type", true, seen)) {
		seen = StripPrefix(seen);
	} else {
		seen = "string";
	}
	type.observed = type.observed.empty() ? seen : Widen(type.observed, seen);
}

std::vector<std::string> RowStreamParser::column_types() const {
	std::vector<std::string> out(columns_.size());
	for (size_t i = 0; i < out.size() && i < types_.size(); i++) {
		out[i] = types_[i].declared.empty() ? types_[i].observed : types_[i].declared;
	}
	return out;
}

std::vector<bool> RowStreamParser::column_declared() const {
	std::vector<bool> out(columns_.size(), false);
	for (size_t i = 0; i < out.size() && i < types_.size(); i++) {
		out[i] = !types_[i].declared.empty();
	}
	return out;
}

void RowStreamParser::Compact() {
	// Everything already consumed, whether or not a row is open.
	//
	// This used to give up as soon as a row was open, on the grounds that
	// pending_from_ is an absolute offset and dropping a prefix would shift the
	// text a value is read from. True, and the answer is to shift the offset
	// rather than to stop: a peer that opens a <row> and never closes it — or
	// sends it endless children — otherwise grows this buffer for the rest of
	// the document with nothing to reclaim it, and a cap on the UNCONSUMED bytes
	// does not see it because those stay small while the buffer grows.
	size_t upto = pos_;
	if (!pending_field_.empty() && pending_from_ < upto) {
		// A field is open and its text starts here, unread. Keep it.
		upto = pending_from_;
	}
	if (upto == 0) {
		return;
	}
	buffer_.erase(0, upto);
	pos_ -= upto;
	if (!pending_field_.empty()) {
		pending_from_ -= upto;
	}
}

bool RowStreamParser::Next(std::vector<Cell> &out) {
	Compact();
	Tag tag;
	for (;;) {
		size_t resume = pos_;
		if (!NextTag(buffer_, pos_, tag, &resume)) {
			// No COMPLETE tag from here. Whether that is "wait" or "that was
			// everything" is the caller's to decide - it knows whether the peer
			// is done - and either way there is no row to hand back now.
			pos_ = resume;
			return false;
		}
		pos_ = tag.end;
		const std::string local = LocalName(tag.qname);

		if (tag.is_close) {
			// Clamped. Unmatched leading close tags drove this negative, after
			// which row_depth went negative too, every `row_depth >= 0` guard
			// failed, and the function returned an EMPTY rowset with no error —
			// indistinguishable from "no catalogs visible to this account",
			// which this layer documents as a meaningful answer.
			if (depth_ > 0) {
				depth_--;
			}
			if (schema_depth_ >= 0 && depth_ <= schema_depth_) {
				schema_depth_ = -1;
			}
			// depth has already been decremented, so a direct child of <row>
			// closes at row_depth + 1: <row> itself sits AT row_depth.
			if (!pending_field_.empty() && row_depth_ >= 0 && depth_ == row_depth_ + 1) {
				// Closing a direct child of <row>: its text is the value.
				SetCell(ColumnFor(pending_field_), TextUntilMarkup(buffer_, pending_from_));
				pending_field_.clear();
			}
			if (row_depth_ >= 0 && depth_ == row_depth_ && local == "row") {
				out.clear();
				out.swap(row_);
				row_depth_ = -1;
				// Defensive. Reaching here needs depth_ == row_depth_ after the
				// decrement, and the branch above — which clears this — fires at
				// row_depth_ + 1, so the two are mutually exclusive and no input
				// was found that leaves a field open across an emitted row. If
				// one exists, a stale name would attach the NEXT row's first
				// value to the wrong column, and it would do it silently.
				pending_field_.clear();
				return true;
			}
			continue;
		}

		if (tag.self_closing) {
			// A self-closing child of <row> is an empty value, which is distinct
			// from an absent column.
			if (row_depth_ >= 0 && depth_ == row_depth_ + 1) {
				const uint32_t column = ColumnFor(DecodeXmlName(local));
				ObserveType(column, tag.attrs_begin, tag.attrs_end);
				SetCell(column, std::string());
			} else if (schema_depth_ >= 0 && depth_ == schema_depth_ + 2 && local == "element") {
				DeclareColumn(tag.attrs_begin, tag.attrs_end);
			}
			continue;
		}

		// The schema block that precedes the rows:
		//   <xsd:complexType name="row"><xsd:sequence><xsd:element name=.. type=../>
		// It lists every column in the server's order, including one no row has
		// a value for, and the type of each that has a fixed one.
		if (row_depth_ < 0) {
			if (schema_depth_ < 0 && local == "complexType") {
				std::string name;
				if (AttributeIn(buffer_, tag.attrs_begin, tag.attrs_end, "name", false, name) && name == "row") {
					schema_depth_ = depth_;
				}
			} else if (schema_depth_ >= 0 && depth_ == schema_depth_ + 2 && local == "element") {
				DeclareColumn(tag.attrs_begin, tag.attrs_end);
			}
		}

		if (local == "row" && row_depth_ < 0) {
			row_depth_ = depth_;
			row_.clear();
			depth_++;
			continue;
		}
		if (row_depth_ >= 0 && depth_ == row_depth_ + 1) {
			pending_field_ = DecodeXmlName(local);
			pending_from_ = tag.end;
			ObserveType(ColumnFor(pending_field_), tag.attrs_begin, tag.attrs_end);
		}
		depth_++;
	}
}

const int64_t ColumnMap::NO_OUTPUT;

ColumnMap::ColumnMap(const std::string &table, const std::vector<std::pair<std::string, int64_t>> &requested) {
	for (const auto &entry : requested) {
		const std::string &name = entry.first;
		const int64_t out = entry.second;
		// emplace, not [] — the FIRST requested column wins a name two of them
		// could both claim, so a duplicate request cannot silently redirect an
		// earlier one.
		keys_.emplace(name, out);
		keys_.emplace(table + "[" + name + "]", out);
		keys_.emplace("[" + name + "]", out);
	}
}

void ColumnMap::Extend(const std::vector<std::string> &discovered) {
	while (mapping_.size() < discovered.size()) {
		const auto found = keys_.find(discovered[mapping_.size()]);
		mapping_.push_back(found == keys_.end() ? NO_OUTPUT : found->second);
	}
}

Rowset ParseRowset(const std::string &text) {
	// One scanner, two entry points. Everything this function used to do inline
	// now lives in RowStreamParser, so the streaming path and the whole-document
	// path cannot disagree about what a row is.
	//
	// Fed in slices, the way the streaming path feeds it. Next() compacts the
	// parser's buffer before every row, so handing it the whole document made
	// each row cost a move of everything after it: quadratic in the size of the
	// response.
	static const size_t SLICE = 64 * 1024;
	RowStreamParser parser;
	Rowset out;
	std::vector<Cell> row;
	for (size_t offset = 0; offset < text.size(); offset += SLICE) {
		const size_t n = text.size() - offset < SLICE ? text.size() - offset : SLICE;
		parser.Append(text.data() + offset, n);
		while (parser.Next(row)) {
			out.AppendRow(std::move(row));
		}
	}
	parser.Finish();
	while (parser.Next(row)) {
		out.AppendRow(std::move(row));
	}
	// AFTER the rows: a column that is null in every row until the last is not
	// in the union until that row has been seen.
	out.columns = parser.columns();
	out.column_types = parser.column_types();
	out.column_declared = parser.column_declared();
	return out;
}

void AppendRowset(Rowset &into, Rowset &&from) {
	if (into.cells.size() + from.cells.size() > UINT32_MAX) {
		throw ProtocolError("rowset exceeds the addressable number of cells");
	}
	into.column_types.resize(into.columns.size());
	into.column_declared.resize(into.columns.size(), false);
	std::vector<uint32_t> mapping(from.columns.size());
	for (size_t i = 0; i < from.columns.size(); i++) {
		size_t at = into.ColumnIndex(from.columns[i]);
		if (at == Rowset::NO_COLUMN) {
			at = into.columns.size();
			into.columns.push_back(from.columns[i]);
			into.column_types.push_back(std::string());
			into.column_declared.push_back(false);
		}
		if (i < from.column_declared.size() && from.column_declared[i]) {
			into.column_declared[at] = true;
		}
		mapping[i] = static_cast<uint32_t>(at);
		const std::string type = i < from.column_types.size() ? from.column_types[i] : std::string();
		std::string &mine = into.column_types[at];
		if (mine.empty()) {
			mine = type;
		} else if (!type.empty()) {
			mine = Widen(mine, type);
		}
	}
	const uint32_t base = static_cast<uint32_t>(into.cells.size());
	for (auto &cell : from.cells) {
		cell.column = mapping[cell.column];
		into.cells.push_back(std::move(cell));
	}
	for (size_t r = 1; r < from.row_starts.size(); r++) {
		into.row_starts.push_back(base + from.row_starts[r]);
	}
}

namespace {

//! Split `[a].[b].[c]` into a, b, c. A `]]` inside brackets is a literal `]`.
//! False unless the WHOLE name is in that form.
bool SplitBracketed(const std::string &name, std::vector<std::string> &parts) {
	parts.clear();
	size_t at = 0;
	while (at < name.size()) {
		if (name[at] != '[') {
			return false;
		}
		at++;
		std::string part;
		for (;;) {
			if (at >= name.size()) {
				return false;
			}
			if (name[at] == ']') {
				if (at + 1 < name.size() && name[at + 1] == ']') {
					part.push_back(']');
					at += 2;
					continue;
				}
				at++;
				break;
			}
			part.push_back(name[at++]);
		}
		parts.push_back(part);
		if (at == name.size()) {
			return true;
		}
		if (name[at] != '.') {
			return false;
		}
		at++;
	}
	return false;
}

std::string LowerAscii(std::string s) {
	for (auto &c : s) {
		if (c >= 'A' && c <= 'Z') {
			c = static_cast<char>(c - 'A' + 'a');
		}
	}
	return s;
}

}  // namespace

std::vector<std::string> ShortColumnNames(const std::vector<std::string> &full) {
	std::vector<std::string> shorts(full.size());
	std::vector<std::string> qualified(full.size());
	std::vector<std::string> parts;
	for (size_t i = 0; i < full.size(); i++) {
		const std::string &name = full[i];
		shorts[i] = name;
		qualified[i] = name;
		std::vector<std::string> lead;
		std::string tail;
		if (SplitBracketed(name, parts)) {
			const size_t n = parts.size();
			const std::string &last = parts[n - 1];
			if (n >= 3 && last == "MEMBER_CAPTION") {
				tail = parts[n - 2];
				lead.assign(parts.begin(), parts.end() - 2);
			} else if (n >= 3 && last.compare(0, 7, "MEMBER_") == 0 && last.size() > 7) {
				tail = parts[n - 2] + "_" + last.substr(7);
				lead.assign(parts.begin(), parts.end() - 2);
			} else {
				tail = last;
				lead.assign(parts.begin(), parts.end() - 1);
			}
		} else {
			// DAX: Table[Column] or 'My Table'[Column].
			const size_t open = name.find('[');
			if (open == std::string::npos || open == 0 || name[name.size() - 1] != ']') {
				continue;
			}
			std::vector<std::string> column;
			if (!SplitBracketed(name.substr(open), column) || column.size() != 1) {
				continue;
			}
			tail = column[0];
			std::string table = name.substr(0, open);
			if (table.size() >= 2 && table[0] == '\'' && table[table.size() - 1] == '\'') {
				table = table.substr(1, table.size() - 2);
			}
			lead.push_back(table);
		}
		if (tail.empty()) {
			continue;
		}
		shorts[i] = tail;
		// Qualified form: the leading segments, minus consecutive repeats - a
		// tabular model reports [Table].[Column].[Column] - then the tail.
		std::string q;
		for (size_t k = 0; k < lead.size(); k++) {
			const std::string lower = LowerAscii(lead[k]);
			const bool repeats_next = (k + 1 < lead.size()) ? lower == LowerAscii(lead[k + 1]) : lower == LowerAscii(tail);
			if (lead[k].empty() || repeats_next) {
				continue;
			}
			q += lead[k];
			q += "_";
		}
		qualified[i] = q + tail;
	}

	// Collisions, without case: qualify every member of a colliding group.
	std::map<std::string, int> count;
	for (const auto &name : shorts) {
		count[LowerAscii(name)]++;
	}
	std::vector<std::string> out(full.size());
	for (size_t i = 0; i < full.size(); i++) {
		out[i] = count[LowerAscii(shorts[i])] > 1 ? qualified[i] : shorts[i];
	}
	// Whatever still collides gets a number; the first keeps its name.
	std::set<std::string> taken;
	for (size_t i = 0; i < out.size(); i++) {
		std::string candidate = out[i];
		for (int n = 2; !taken.insert(LowerAscii(candidate)).second; n++) {
			candidate = out[i] + "_" + std::to_string(n);
		}
		out[i] = candidate;
	}
	return out;
}

std::string DescribeResponseShape(const std::string &text) {
	static const size_t PART_LIMIT = 256 * 1024;
	// "<row>" or "<row ...>", but not "<rowset" or any other name starting so.
	size_t row = std::string::npos;
	for (size_t at = text.find("<row"); at != std::string::npos; at = text.find("<row", at + 4)) {
		const char next = at + 4 < text.size() ? text[at + 4] : '\0';
		if (next == '>' || next == '/' || XmlSpace(next)) {
			row = at;
			break;
		}
	}
	const size_t head_end = row == std::string::npos ? text.size() : row;
	std::string out = text.substr(0, head_end < PART_LIMIT ? head_end : PART_LIMIT);
	if (head_end > PART_LIMIT) {
		out += "\n[cut: the part before the first row is " + std::to_string(head_end) + " bytes]";
	}
	if (row == std::string::npos) {
		out += "\n[no row in this response]";
		return out;
	}
	out += "\n[first row, values removed]\n";
	size_t end = text.find("</row>", row);
	end = end == std::string::npos ? text.size() : end + 6;
	if (end - row > PART_LIMIT) {
		end = row + PART_LIMIT;
	}
	// Tags are copied; anything between them that is not whitespace becomes one
	// marker, so a value's length is not disclosed either.
	bool in_tag = false;
	bool marked = false;
	for (size_t i = row; i < end; i++) {
		const char c = text[i];
		if (c == '<') {
			in_tag = true;
			marked = false;
		}
		if (in_tag) {
			out.push_back(c);
			if (c == '>') {
				in_tag = false;
			}
		} else if (!XmlSpace(c) && !marked) {
			out += "#";
			marked = true;
		}
	}
	return out;
}

Fault FindFault(const std::string &text) {
	Fault fault;
	// An error can also arrive INSIDE an otherwise normal response, with no SOAP
	// Fault at all:
	//   <root ...:empty><Exception xmlns="...:exception"/>
	//     <Messages xmlns="...:exception"><Error ErrorCode=".." Description=".."/></Messages></root>
	// The server does this when a statement fails after it has begun answering -
	// an MDX query whose set grows too large, for one. Read as a rowset that is
	// zero rows and no columns, which is indistinguishable from "no data".
	if (text.find("xml-analysis:exception") != std::string::npos) {
		std::string description;
		if (FindAttribute(text, "Error", "Description", description)) {
			fault.present = true;
			fault.message = description;
			FindAttribute(text, "Error", "ErrorCode", fault.code);
			return fault;
		}
	}
	// Cheap reject first: a fault is rare and this runs on every response.
	if (text.find("Fault") == std::string::npos && text.find("faultcode") == std::string::npos) {
		return fault;
	}
	std::string code;
	std::string message;
	const bool has_code = FindElementText(text, "faultcode", code);
	const bool has_message = FindElementText(text, "faultstring", message);
	if (!has_code && !has_message) {
		return fault;
	}
	fault.present = true;
	fault.code = code;
	fault.message = message;
	return fault;
}

bool HasElement(const std::string &text, const std::string &local_name) {
	size_t pos = 0;
	Tag tag;
	while (NextTag(text, pos, tag)) {
		pos = tag.end;
		// No is_close/self_closing filter, deliberately: presence is the
		// question, and <CellData/> is present.
		if (LocalName(tag.qname) == local_name) {
			return true;
		}
	}
	return false;
}

bool FindElementText(const std::string &text, const std::string &local_name, std::string &out) {
	size_t pos = 0;
	Tag tag;
	while (NextTag(text, pos, tag)) {
		pos = tag.end;
		if (tag.is_close || tag.self_closing) {
			continue;
		}
		if (LocalName(tag.qname) != local_name) {
			continue;
		}
		out = TextUntilMarkup(text, tag.end);
		// Trim: fault text is routinely pretty-printed onto its own line.
		const size_t first = out.find_first_not_of(" \t\r\n");
		if (first == std::string::npos) {
			out.clear();
			return true;
		}
		const size_t last = out.find_last_not_of(" \t\r\n");
		out = out.substr(first, last - first + 1);
		return true;
	}
	return false;
}

bool FindAttribute(const std::string &text, const std::string &local_name, const std::string &attribute,
				   std::string &out) {
	size_t pos = 0;
	Tag tag;
	while (NextTag(text, pos, tag)) {
		pos = tag.end;
		if (tag.is_close) {
			continue;
		}
		if (LocalName(tag.qname) != local_name) {
			continue;
		}
		const std::string attrs = text.substr(tag.attrs_begin, tag.attrs_end - tag.attrs_begin);
		size_t at = 0;
		while ((at = attrs.find(attribute, at)) != std::string::npos) {
			// Must be a whole attribute name, not a suffix of a longer one.
			const bool left_ok = (at == 0) || XmlSpace(attrs[at - 1]);
			size_t after = at + attribute.size();
			while (after < attrs.size() && XmlSpace(attrs[after])) {
				after++;
			}
			if (!left_ok || after >= attrs.size() || attrs[after] != '=') {
				at += attribute.size();
				continue;
			}
			after++;
			while (after < attrs.size() && XmlSpace(attrs[after])) {
				after++;
			}
			if (after >= attrs.size() || (attrs[after] != '"' && attrs[after] != '\'')) {
				return false;
			}
			const char quote = attrs[after];
			const size_t value_start = after + 1;
			const size_t value_end = attrs.find(quote, value_start);
			if (value_end == std::string::npos) {
				return false;
			}
			out = DecodeEntities(attrs.substr(value_start, value_end - value_start));
			return true;
		}
	}
	return false;
}

}  // namespace xmla
