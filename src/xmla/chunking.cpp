#include "xmla/chunking.hpp"

#include "xmla/errors.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace xmla {
namespace chunking {

namespace {

bool Space(char c) {
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool WordStart(char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool WordChar(char c) {
	return WordStart(c) || (c >= '0' && c <= '9');
}

std::string Upper(std::string s) {
	for (auto &c : s) {
		if (c >= 'a' && c <= 'z') {
			c = static_cast<char>(c - 'a' + 'A');
		}
	}
	return s;
}

std::string Trim(const std::string &s) {
	size_t b = 0;
	size_t e = s.size();
	while (b < e && Space(s[b])) {
		b++;
	}
	while (e > b && Space(s[e - 1])) {
		e--;
	}
	return s.substr(b, e - b);
}

//! Double every `quote` in `s`.
std::string Doubled(const std::string &s, char quote) {
	std::string out;
	for (char c : s) {
		out.push_back(c);
		if (c == quote) {
			out.push_back(c);
		}
	}
	return out;
}

//! If s[i] opens a comment, a string, a quoted name or a bracketed name, move i
//! past it and return true. An unterminated one runs to the end.
bool SkipOpaque(const std::string &s, size_t &i) {
	if (s.compare(i, 2, "//") == 0 || s.compare(i, 2, "--") == 0) {
		const size_t nl = s.find('\n', i);
		i = nl == std::string::npos ? s.size() : nl + 1;
		return true;
	}
	if (s.compare(i, 2, "/*") == 0) {
		const size_t close = s.find("*/", i + 2);
		i = close == std::string::npos ? s.size() : close + 2;
		return true;
	}
	const char c = s[i];
	if (c == '"' || c == '\'' || c == '[') {
		const char close = c == '[' ? ']' : c;
		i++;
		while (i < s.size()) {
			if (s[i] == close) {
				if (i + 1 < s.size() && s[i + 1] == close) {
					i += 2;
					continue;
				}
				i++;
				return true;
			}
			i++;
		}
		return true;
	}
	return false;
}

//! s[i] is '('. Move i past its matching ')'. False if there is none.
bool SkipParens(const std::string &s, size_t &i) {
	int depth = 0;
	while (i < s.size()) {
		if (SkipOpaque(s, i)) {
			continue;
		}
		if (s[i] == '(') {
			depth++;
		} else if (s[i] == ')') {
			depth--;
			if (depth == 0) {
				i++;
				return true;
			}
		}
		i++;
	}
	return false;
}

struct Word {
	size_t begin;
	size_t end;
	std::string upper;
};

//! Every bare word outside comments, strings, names and parentheses.
std::vector<Word> TopLevelWords(const std::string &s) {
	std::vector<Word> words;
	size_t i = 0;
	while (i < s.size()) {
		if (SkipOpaque(s, i)) {
			continue;
		}
		if (s[i] == '(') {
			if (!SkipParens(s, i)) {
				break;
			}
			continue;
		}
		if (WordStart(s[i])) {
			Word w;
			w.begin = i;
			while (i < s.size() && WordChar(s[i])) {
				i++;
			}
			w.end = i;
			w.upper = Upper(s.substr(w.begin, w.end - w.begin));
			words.push_back(w);
			continue;
		}
		i++;
	}
	return words;
}

void SkipTrivia(const std::string &s, size_t &i) {
	while (i < s.size()) {
		if (Space(s[i])) {
			i++;
			continue;
		}
		if (s.compare(i, 2, "//") == 0 || s.compare(i, 2, "--") == 0 || s.compare(i, 2, "/*") == 0) {
			SkipOpaque(s, i);
			continue;
		}
		return;
	}
}

const char *const kUsePlaceholder = "; write {{chunk}} in the statement where the values belong";

std::string WrapDax(const std::string &s, const std::string &filter) {
	const std::vector<Word> words = TopLevelWords(s);
	size_t evaluates = 0;
	size_t begin = 0;
	size_t end = s.size();
	for (const auto &w : words) {
		if (w.upper == "EVALUATE") {
			evaluates++;
			begin = w.end;
		} else if (evaluates == 1 && end == s.size() && (w.upper == "ORDER" || w.upper == "START")) {
			end = w.begin;
		}
	}
	if (evaluates != 1) {
		throw ProtocolError(std::string("a chunked DAX statement needs exactly one EVALUATE") + kUsePlaceholder);
	}
	// A trailing separator belongs after the wrapper, not inside it.
	size_t expr_end = end;
	while (expr_end > begin && (Space(s[expr_end - 1]) || s[expr_end - 1] == ';')) {
		expr_end--;
	}
	const std::string expression = Trim(s.substr(begin, expr_end - begin));
	if (expression.empty()) {
		throw ProtocolError(std::string("found no table expression after EVALUATE") + kUsePlaceholder);
	}
	// Each part on its own line, so a line comment that ends the expression
	// cannot swallow the filter.
	return s.substr(0, begin) + " CALCULATETABLE(\n" + expression + "\n, " + filter + "\n)\n" + s.substr(end);
}

std::string WrapMdx(const std::string &s, const std::string &set) {
	const std::vector<Word> words = TopLevelWords(s);
	for (const auto &w : words) {
		if (w.upper != "FROM") {
			continue;
		}
		size_t begin = w.end;
		SkipTrivia(s, begin);
		size_t end = begin;
		if (begin < s.size() && s[begin] == '(') {
			if (!SkipParens(s, end)) {
				break;
			}
		} else if (begin < s.size() && s[begin] == '[') {
			SkipOpaque(s, end);
		} else if (begin < s.size() && WordStart(s[begin])) {
			while (end < s.size() && WordChar(s[end])) {
				end++;
			}
		} else {
			break;
		}
		return s.substr(0, begin) + "(SELECT " + set + " ON 0 FROM " + s.substr(begin, end - begin) + ")" +
			   s.substr(end);
	}
	throw ProtocolError(std::string("found no FROM <cube> to restrict in the MDX statement") + kUsePlaceholder);
}

bool LooksNumeric(const std::string &v) {
	if (v.empty()) {
		return false;
	}
	bool digit = false;
	for (char c : v) {
		if (c >= '0' && c <= '9') {
			digit = true;
		} else if (c != '+' && c != '-' && c != '.' && c != 'e' && c != 'E') {
			return false;
		}
	}
	return digit;
}

struct DateParts {
	int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
};

DateParts ParseDate(const std::string &v) {
	DateParts d;
	char sep = 0;
	const int n = std::sscanf(v.c_str(), "%4d-%2d-%2d%c%2d:%2d:%2d", &d.year, &d.month, &d.day, &sep, &d.hour,
							  &d.minute, &d.second);
	const bool date_only = n == 3;
	const bool date_time = n == 7 && (sep == ' ' || sep == 'T');
	if ((!date_only && !date_time) || d.month < 1 || d.month > 12 || d.day < 1 || d.day > 31 || d.hour > 23 ||
		d.minute > 59 || d.second > 59 || d.hour < 0 || d.minute < 0 || d.second < 0) {
		throw ProtocolError("chunk value '" + v + "' is not a date (YYYY-MM-DD or YYYY-MM-DD hh:mm:ss)");
	}
	return d;
}

std::string DaxLiteral(LiteralKind kind, const std::string &v) {
	if (kind == LiteralKind::TEXT) {
		return "\"" + Doubled(v, '"') + "\"";
	}
	if (kind == LiteralKind::NUMBER) {
		if (!LooksNumeric(v)) {
			throw ProtocolError("chunk value '" + v + "' is not a number");
		}
		return v;
	}
	const DateParts d = ParseDate(v);
	char buf[96];
	std::snprintf(buf, sizeof(buf), "(DATE(%d, %d, %d) + TIME(%d, %d, %d))", d.year, d.month, d.day, d.hour, d.minute,
				  d.second);
	return buf;
}

std::string MdxKey(LiteralKind kind, const std::string &v) {
	if (kind == LiteralKind::NUMBER && !LooksNumeric(v)) {
		throw ProtocolError("chunk value '" + v + "' is not a number");
	}
	if (kind == LiteralKind::DATE) {
		const DateParts d = ParseDate(v);
		char buf[64];
		std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d", d.year, d.month, d.day, d.hour, d.minute,
					  d.second);
		return buf;
	}
	return Doubled(v, ']');
}

//! Read `[name]` at s[i], with `]]` as a literal `]`. False if not one.
bool ReadBracketed(const std::string &s, size_t &i, std::string &out) {
	if (i >= s.size() || s[i] != '[') {
		return false;
	}
	out.clear();
	i++;
	while (i < s.size()) {
		if (s[i] == ']') {
			if (i + 1 < s.size() && s[i + 1] == ']') {
				out.push_back(']');
				i += 2;
				continue;
			}
			i++;
			return !out.empty();
		}
		out.push_back(s[i++]);
	}
	return false;
}

//! Rethrow `error` as the same class with `prefix` in front of its message.
[[noreturn]] void RethrowWithPrefix(const XmlaError &error, const std::string &prefix) {
	const std::string message = prefix + ": " + error.message();
	if (dynamic_cast<const AuthorizationError *>(&error)) {
		throw AuthorizationError(message, error.detail());
	}
	if (dynamic_cast<const AuthenticationError *>(&error)) {
		throw AuthenticationError(message, error.detail());
	}
	if (dynamic_cast<const ServerError *>(&error)) {
		throw ServerError(message, error.detail());
	}
	if (dynamic_cast<const TimeoutError *>(&error)) {
		throw TimeoutError(message, error.detail());
	}
	if (dynamic_cast<const ConnectionError *>(&error)) {
		throw ConnectionError(message, error.detail());
	}
	if (dynamic_cast<const NegotiationError *>(&error)) {
		throw NegotiationError(message, error.detail());
	}
	if (dynamic_cast<const ProtocolError *>(&error)) {
		throw ProtocolError(message, error.detail());
	}
	throw XmlaError(message, error.detail());
}

}  // namespace

std::string ChunkColumn::Reference() const {
	if (language == Language::DAX) {
		return "'" + Doubled(table, '\'') + "'[" + Doubled(column, ']') + "]";
	}
	return "[" + Doubled(table, ']') + "].[" + Doubled(column, ']') + "]";
}

Language LanguageOf(const std::string &statement) {
	size_t i = 0;
	SkipTrivia(statement, i);
	size_t end = i;
	while (end < statement.size() && WordChar(statement[end])) {
		end++;
	}
	const std::string keyword = Upper(statement.substr(i, end - i));
	if (keyword == "EVALUATE" || keyword == "DEFINE" || keyword == "VAR") {
		return Language::DAX;
	}
	if (keyword == "SELECT" || keyword == "WITH") {
		return Language::MDX;
	}
	throw ProtocolError("a chunked statement must begin with EVALUATE, DEFINE, VAR, SELECT or WITH");
}

ChunkColumn ParseChunkColumn(const std::string &text) {
	const std::string s = Trim(text);
	ChunkColumn out;
	size_t i = 0;
	if (!s.empty() && s[0] == '[') {
		// [Dimension].[Hierarchy]
		out.language = Language::MDX;
		if (ReadBracketed(s, i, out.table) && i < s.size() && s[i] == '.' && ReadBracketed(s, ++i, out.column) &&
			i == s.size()) {
			return out;
		}
	} else if (!s.empty()) {
		// 'Table'[Column] or Table[Column]
		out.language = Language::DAX;
		bool table_ok = false;
		if (s[0] == '\'') {
			i = 1;
			while (i < s.size()) {
				if (s[i] == '\'') {
					if (i + 1 < s.size() && s[i + 1] == '\'') {
						out.table.push_back('\'');
						i += 2;
						continue;
					}
					i++;
					table_ok = !out.table.empty();
					break;
				}
				out.table.push_back(s[i++]);
			}
		} else {
			while (i < s.size() && WordChar(s[i])) {
				out.table.push_back(s[i++]);
			}
			table_ok = !out.table.empty();
		}
		if (table_ok && ReadBracketed(s, i, out.column) && i == s.size()) {
			return out;
		}
	}
	throw ProtocolError("chunk_column must be 'Table'[Column] for DAX or [Dimension].[Hierarchy] for MDX, not: " +
						text);
}

std::string RenderValues(const ChunkColumn &column, LiteralKind kind, const std::vector<std::string> &values) {
	std::string out = "{";
	for (size_t i = 0; i < values.size(); i++) {
		if (i > 0) {
			out += ", ";
		}
		if (column.language == Language::DAX) {
			out += DaxLiteral(kind, values[i]);
		} else {
			out += column.Reference() + ".&[" + MdxKey(kind, values[i]) + "]";
		}
	}
	return out + "}";
}

std::vector<std::vector<std::string>> GroupValues(const std::vector<std::string> &values, size_t size) {
	std::vector<std::vector<std::string>> groups;
	if (size == 0) {
		size = 1;
	}
	for (size_t i = 0; i < values.size(); i += size) {
		const size_t end = std::min(values.size(), i + size);
		groups.emplace_back(values.begin() + static_cast<std::ptrdiff_t>(i),
							values.begin() + static_cast<std::ptrdiff_t>(end));
	}
	return groups;
}

std::vector<std::string> SortAndBound(const std::vector<std::string> &values, const std::string &from,
									  const std::string &to) {
	std::set<std::string> sorted;
	for (const auto &v : values) {
		if (v.empty() || (!from.empty() && v < from) || (!to.empty() && v > to)) {
			continue;
		}
		sorted.insert(v);
	}
	return std::vector<std::string>(sorted.begin(), sorted.end());
}

std::string BuildChunkStatement(const std::string &statement, const ChunkColumn &column, LiteralKind kind,
								const std::vector<std::string> &values) {
	if (LanguageOf(statement) != column.language) {
		throw ProtocolError(column.language == Language::DAX
								? "chunk_column is a DAX column but the statement is MDX; use [Dimension].[Hierarchy]"
								: "chunk_column is an MDX hierarchy but the statement is DAX; use 'Table'[Column]");
	}
	const std::string rendered = RenderValues(column, kind, values);
	static const std::string kPlaceholder = "{{chunk}}";
	if (statement.find(kPlaceholder) != std::string::npos) {
		std::string out;
		size_t at = 0;
		for (;;) {
			const size_t hit = statement.find(kPlaceholder, at);
			if (hit == std::string::npos) {
				out += statement.substr(at);
				return out;
			}
			out += statement.substr(at, hit - at);
			out += rendered;
			at = hit + kPlaceholder.size();
		}
	}
	if (column.language == Language::DAX) {
		return WrapDax(statement, column.Reference() + " IN " + rendered);
	}
	return WrapMdx(statement, rendered);
}

std::string DiscoveryStatement(const ChunkColumn &column) {
	return "EVALUATE VALUES(" + column.Reference() + ")";
}

std::string DescribeChunk(const std::vector<std::string> &values) {
	if (values.empty()) {
		return "chunk";
	}
	if (values.size() == 1) {
		return "chunk " + values.front();
	}
	return "chunk " + values.front() + " .. " + values.back() + " (" + std::to_string(values.size()) + " values)";
}

namespace {

//! A run of values, by position in the flat list. Splitting a range gives two
//! with different starts, so a start identifies a result and orders it.
struct Range {
	size_t begin;
	size_t end;
};

struct Shared {
	std::mutex mutex;
	std::condition_variable wake;
	std::deque<Range> queue;
	size_t active = 0;
	bool stop = false;
	std::exception_ptr error;
	std::map<size_t, Rowset> results;
	//! Logins are made one at a time: the security library underneath has
	//! never been asked to run several at once.
	std::mutex open_mutex;
};

}  // namespace

Rowset ExecuteChunked(std::unique_ptr<Session> &session, const std::string &statement, const std::string &catalog,
					  const ChunkColumn &column, LiteralKind kind,
					  const std::vector<std::vector<std::string>> &groups, const ChunkRun &run) {
	std::vector<std::string> values;
	Shared shared;
	for (const auto &group : groups) {
		Range range;
		range.begin = values.size();
		values.insert(values.end(), group.begin(), group.end());
		range.end = values.size();
		if (range.end > range.begin) {
			shared.queue.push_back(range);
		}
	}

	// Run one range on `mine`, leaving its rows in shared.results - or, when it
	// ran out of time and holds more than one value, its two halves on the queue.
	const auto run_range = [&](std::unique_ptr<Session> &mine, const Range &range) {
		if (run.before_chunk) {
			run.before_chunk();
		}
		const std::vector<std::string> part(values.begin() + static_cast<std::ptrdiff_t>(range.begin),
											values.begin() + static_cast<std::ptrdiff_t>(range.end));
		const std::string query = BuildChunkStatement(statement, column, kind, part);
		const auto reopen = [&]() {
			std::lock_guard<std::mutex> lock(shared.open_mutex);
			mine.reset();
			mine = run.reopen();
		};
		bool retried = false;
		for (;;) {
			const auto started = std::chrono::steady_clock::now();
			const auto seconds = [&]() {
				return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
			};
			const auto fail = [&](const XmlaError &error, const std::string &what) {
				char took[48];
				std::snprintf(took, sizeof(took), " after %.0f s", seconds());
				RethrowWithPrefix(error, DescribeChunk(part) + " " + what + took);
			};
			try {
				if (!mine) {
					reopen();
				}
				mine->SetQueryTimeout(run.timeout_after_seconds);
				Rowset rows = mine->Execute(query, catalog);
				std::lock_guard<std::mutex> lock(shared.mutex);
				shared.results[range.begin] = std::move(rows);
				return;
			} catch (const TimeoutError &error) {
				// The connection is gone. With a way to get another, a range of
				// several values is tried again as two smaller ones.
				if (part.size() > 1 && run.reopen) {
					const size_t mid = range.begin + part.size() / 2;
					mine.reset();
					std::lock_guard<std::mutex> lock(shared.mutex);
					shared.queue.push_front(Range {mid, range.end});
					shared.queue.push_front(Range {range.begin, mid});
					return;
				}
				fail(error, "was stopped at the time limit");
			} catch (const XmlaError &error) {
				const bool dropped = dynamic_cast<const ConnectionError *>(&error) != nullptr;
				const bool timed_out = run.no_retry_after_seconds > 0 && seconds() >= run.no_retry_after_seconds;
				if (dropped && !retried && !timed_out && run.reopen) {
					retried = true;
					try {
						reopen();
						continue;
					} catch (const XmlaError &) {
						// Report the failure that started this, not the reconnect's.
					}
				}
				fail(error, "failed");
			}
		}
	};

	// Take ranges until none are left and nobody is still working on one that
	// might split.
	const auto work = [&](std::unique_ptr<Session> &mine) {
		for (;;) {
			Range range;
			{
				std::unique_lock<std::mutex> lock(shared.mutex);
				shared.wake.wait(lock,
								 [&]() { return shared.stop || !shared.queue.empty() || shared.active == 0; });
				if (shared.stop || shared.queue.empty()) {
					return;
				}
				range = shared.queue.front();
				shared.queue.pop_front();
				shared.active++;
			}
			try {
				run_range(mine, range);
			} catch (...) {
				std::lock_guard<std::mutex> lock(shared.mutex);
				if (!shared.error) {
					shared.error = std::current_exception();
				}
				shared.stop = true;
			}
			{
				std::lock_guard<std::mutex> lock(shared.mutex);
				shared.active--;
			}
			shared.wake.notify_all();
		}
	};

	size_t extra = 0;
	if (run.parallel > 1 && run.reopen && shared.queue.size() > 1) {
		extra = std::min(run.parallel, shared.queue.size()) - 1;
	}
	std::vector<std::thread> threads;
	for (size_t i = 0; i < extra; i++) {
		threads.emplace_back([&work]() {
			std::unique_ptr<Session> own;
			work(own);
		});
	}
	work(session);
	for (auto &thread : threads) {
		thread.join();
	}
	if (shared.error) {
		std::rethrow_exception(shared.error);
	}

	Rowset all;
	for (auto &entry : shared.results) {
		AppendRowset(all, std::move(entry.second));
	}
	return all;
}

}  // namespace chunking
}  // namespace xmla
