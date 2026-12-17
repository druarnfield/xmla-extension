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

// ---------------------------------------------------------------------------
// RunLog
// ---------------------------------------------------------------------------

namespace {
std::mutex &RegistryMutex() {
	static std::mutex mutex;
	return mutex;
}
std::deque<std::pair<std::string, std::shared_ptr<RunLog>>> &Registry() {
	static std::deque<std::pair<std::string, std::shared_ptr<RunLog>>> registry;
	return registry;
}
}  // namespace

std::shared_ptr<RunLog> RunLog::Create(const std::string &run_id) {
	auto log = std::make_shared<RunLog>();
	if (run_id.empty()) {
		return log;
	}
	std::lock_guard<std::mutex> lock(RegistryMutex());
	auto &registry = Registry();
	for (auto it = registry.begin(); it != registry.end(); ++it) {
		if (it->first == run_id) {
			registry.erase(it);
			break;
		}
	}
	registry.emplace_back(run_id, log);
	while (registry.size() > KEPT_RUNS) {
		registry.pop_front();
	}
	return log;
}

std::shared_ptr<RunLog> RunLog::Find(const std::string &run_id) {
	std::lock_guard<std::mutex> lock(RegistryMutex());
	for (const auto &entry : Registry()) {
		if (entry.first == run_id) {
			return entry.second;
		}
	}
	return nullptr;
}

size_t RunLog::Add(const std::vector<std::string> &values, const std::string &status) {
	std::lock_guard<std::mutex> lock(mutex_);
	ChunkLogEntry entry;
	entry.values = values;
	entry.status = status;
	entries_.push_back(entry);
	return entries_.size() - 1;
}

void RunLog::Update(size_t index, const std::function<void(ChunkLogEntry &)> &change) {
	std::lock_guard<std::mutex> lock(mutex_);
	if (index < entries_.size()) {
		change(entries_[index]);
	}
}

std::vector<ChunkLogEntry> RunLog::Snapshot() const {
	std::lock_guard<std::mutex> lock(mutex_);
	return entries_;
}

// ---------------------------------------------------------------------------
// ChunkRunner
// ---------------------------------------------------------------------------

ChunkRunner::ChunkRunner(std::unique_ptr<Session> first, std::string statement, std::string catalog,
						 ChunkColumn column, LiteralKind kind, const std::vector<std::vector<std::string>> &groups,
						 ChunkRun run)
	: statement_(std::move(statement)), catalog_(std::move(catalog)), column_(std::move(column)), kind_(kind),
	  run_(std::move(run)), first_(std::move(first)), abort_(std::make_shared<std::atomic<bool>>(false)),
	  stopping_(false), done_values_(0) {
	log_ = RunLog::Create(run_.run_id);
	for (const auto &group : groups) {
		if (group.empty()) {
			continue;
		}
		Range range;
		range.begin = values_.size();
		values_.insert(values_.end(), group.begin(), group.end());
		range.end = values_.size();
		range.log_index = log_->Add(group, "queued");
		queue_.push_back(range);
	}
	cap_ = run_.parallel > 1 ? run_.parallel : 1;
	if (first_) {
		first_->SetAbortFlag(abort_);
	}
}

ChunkRunner::~ChunkRunner() {
	Stop();
	for (auto &thread : threads_) {
		if (thread.joinable()) {
			thread.join();
		}
	}
}

void ChunkRunner::Stop() {
	{
		std::lock_guard<std::mutex> lock(mutex_);
		stop_ = true;
	}
	stopping_.store(true);
	abort_->store(true);
	wake_.notify_all();
}

double ChunkRunner::Progress() const {
	return values_.empty() ? 1.0 : static_cast<double>(done_values_.load()) / static_cast<double>(values_.size());
}

std::unique_ptr<Session> ChunkRunner::ReleaseFirstSession() {
	return std::move(first_);
}

void ChunkRunner::Reopen(std::unique_ptr<Session> &mine) {
	std::lock_guard<std::mutex> lock(open_mutex_);
	mine.reset();
	mine = run_.reopen();
	mine->SetAbortFlag(abort_);
}

void ChunkRunner::RunRange(std::unique_ptr<Session> &mine, const Range &range) {
	if (run_.before_chunk) {
		run_.before_chunk();
	}
	const std::vector<std::string> part(values_.begin() + static_cast<std::ptrdiff_t>(range.begin),
										values_.begin() + static_cast<std::ptrdiff_t>(range.end));
	const std::string query = BuildChunkStatement(statement_, column_, kind_, part);
	log_->Update(range.log_index, [](ChunkLogEntry &entry) { entry.status = "running"; });

	bool retried = false;
	for (;;) {
		const auto started = std::chrono::steady_clock::now();
		const auto seconds = [&]() {
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
		};
		// Record the failure; then either carry on with the other chunks or end
		// the run, as the caller chose.
		const auto fail = [&](const XmlaError &error, const std::string &what) {
			const double took = seconds();
			char suffix[48];
			std::snprintf(suffix, sizeof(suffix), " after %.0f s", took);
			const std::string prefix = DescribeChunk(part) + " " + what + suffix;
			const std::string text = prefix + ": " + error.what();
			log_->Update(range.log_index, [&](ChunkLogEntry &entry) {
				entry.status = "failed";
				entry.seconds = took;
				entry.error = text;
			});
			if (run_.skip_failed) {
				done_values_ += part.size();
				return;
			}
			RethrowWithPrefix(error, prefix);
		};
		try {
			if (!mine) {
				Reopen(mine);
			}
			if (run_.cancel_on_timeout && mine->session_id().empty()) {
				// A session has no id until its first answer, and a query that is
				// stopped at the limit never answers. Get the id first, with the
				// smallest request there is, so there is something to cancel.
				std::map<std::string, std::string> one;
				one["PropertyName"] = "ProviderName";
				mine->SetQueryTimeout(0);
				mine->Discover("DISCOVER_PROPERTIES", one);
			}
			mine->SetQueryTimeout(run_.timeout_after_seconds);
			Rowset rows = mine->Execute(query, catalog_);
			const double took = seconds();
			const uint64_t count = rows.size();
			log_->Update(range.log_index, [&](ChunkLogEntry &entry) {
				entry.status = "done";
				entry.seconds = took;
				entry.rows = count;
			});
			{
				std::lock_guard<std::mutex> lock(mutex_);
				results_.emplace_back(range.begin, std::move(rows));
			}
			done_values_ += part.size();
			return;
		} catch (const TimeoutError &error) {
			if (stopping_.load()) {
				throw;
			}
			// The connection is closed, which should end the query. Say so to the
			// server as well, from a new session, when there is a way to get one.
			const std::string stopped_id = mine ? mine->session_id() : std::string();
			std::string cancel;
			bool have_session = false;
			const bool want_cancel = run_.cancel_on_timeout && !stopped_id.empty();
			if (run_.reopen && (want_cancel || part.size() > 1)) {
				try {
					Reopen(mine);
					have_session = true;
				} catch (const XmlaError &) {
					mine.reset();
				}
			} else {
				// Nothing needs a session right now; the next chunk opens one.
				mine.reset();
			}
			if (have_session && want_cancel) {
				try {
					mine->SetQueryTimeout(0);
					mine->CancelSession(stopped_id);
					cancel = "acknowledged";
				} catch (const XmlaError &refused) {
					cancel = std::string("refused: ") + refused.what();
					if (mine->state() != State::AUTHENTICATED) {
						mine.reset();
					}
				}
				log_->Update(range.log_index, [&](ChunkLogEntry &entry) { entry.cancel = cancel; });
			}
			if (part.size() > 1 && run_.reopen) {
				// Several values: try again as two smaller chunks.
				const size_t mid = range.begin + part.size() / 2;
				const double took = seconds();
				log_->Update(range.log_index, [&](ChunkLogEntry &entry) {
					entry.status = "split";
					entry.seconds = took;
				});
				Range left;
				left.begin = range.begin;
				left.end = mid;
				left.log_index = log_->Add(
					std::vector<std::string>(part.begin(), part.begin() + static_cast<std::ptrdiff_t>(mid - range.begin)),
					"queued");
				Range right;
				right.begin = mid;
				right.end = range.end;
				right.log_index = log_->Add(
					std::vector<std::string>(part.begin() + static_cast<std::ptrdiff_t>(mid - range.begin), part.end()),
					"queued");
				std::lock_guard<std::mutex> lock(mutex_);
				queue_.push_front(right);
				queue_.push_front(left);
				return;
			}
			fail(error, "was stopped at the time limit");
			return;
		} catch (const XmlaError &error) {
			if (stopping_.load()) {
				throw;
			}
			const bool dropped = dynamic_cast<const ConnectionError *>(&error) != nullptr;
			const bool timed_out = run_.no_retry_after_seconds > 0 && seconds() >= run_.no_retry_after_seconds;
			if (dropped && !retried && !timed_out && run_.reopen) {
				retried = true;
				try {
					Reopen(mine);
					continue;
				} catch (const XmlaError &) {
					// Report the failure that started this, not the reconnect's.
					mine.reset();
				}
			}
			if (dropped) {
				// Whatever state it is in, this session is not to be used again.
				mine.reset();
			}
			fail(error, "failed");
			return;
		}
	}
}

void ChunkRunner::Work(std::unique_ptr<Session> &mine, bool until_result) {
	for (;;) {
		Range range;
		{
			std::unique_lock<std::mutex> lock(mutex_);
			wake_.wait(lock, [&]() {
				return stop_ || (until_result && !results_.empty()) || (!queue_.empty() && results_.size() < cap_) ||
					   (queue_.empty() && active_ == 0);
			});
			if (stop_ || (until_result && !results_.empty()) || queue_.empty()) {
				return;
			}
			range = queue_.front();
			queue_.pop_front();
			active_++;
		}
		try {
			RunRange(mine, range);
		} catch (...) {
			{
				std::lock_guard<std::mutex> lock(mutex_);
				if (!error_) {
					error_ = std::current_exception();
				}
				stop_ = true;
			}
			// End the other workers' waits now, not at their time limits.
			stopping_.store(true);
			abort_->store(true);
		}
		{
			std::lock_guard<std::mutex> lock(mutex_);
			active_--;
		}
		wake_.notify_all();
	}
}

void ChunkRunner::Prime() {
	Work(first_, /*until_result=*/true);
	std::lock_guard<std::mutex> lock(mutex_);
	if (error_) {
		std::rethrow_exception(error_);
	}
}

void ChunkRunner::Start() {
	std::lock_guard<std::mutex> lock(mutex_);
	if (started_) {
		return;
	}
	started_ = true;
	size_t count = 0;
	if (!queue_.empty() && !stop_) {
		count = run_.reopen ? std::min(cap_, queue_.size()) : 1;
	}
	workers_ = count;
	for (size_t i = 0; i < count; i++) {
		const bool use_first = i == 0;
		threads_.emplace_back([this, use_first]() {
			std::unique_ptr<Session> own;
			Work(use_first ? first_ : own, /*until_result=*/false);
			{
				std::lock_guard<std::mutex> inner(mutex_);
				workers_--;
			}
			wake_.notify_all();
		});
	}
}

bool ChunkRunner::Next(Rowset &out, size_t *position, const std::function<void()> &poll) {
	std::unique_lock<std::mutex> lock(mutex_);
	for (;;) {
		if (!results_.empty()) {
			if (position) {
				*position = results_.front().first;
			}
			out = std::move(results_.front().second);
			results_.pop_front();
			lock.unlock();
			wake_.notify_all();
			return true;
		}
		if (error_) {
			std::rethrow_exception(error_);
		}
		if (!started_ || workers_ == 0) {
			return false;
		}
		wake_.wait_for(lock, std::chrono::milliseconds(200));
		if (poll) {
			lock.unlock();
			poll();
			lock.lock();
		}
	}
}

Rowset ExecuteChunked(std::unique_ptr<Session> &session, const std::string &statement, const std::string &catalog,
					  const ChunkColumn &column, LiteralKind kind,
					  const std::vector<std::vector<std::string>> &groups, const ChunkRun &run) {
	ChunkRunner runner(std::move(session), statement, catalog, column, kind, groups, run);
	runner.Start();
	std::map<size_t, Rowset> ordered;
	Rowset rows;
	size_t position = 0;
	while (runner.Next(rows, &position, nullptr)) {
		ordered[position] = std::move(rows);
		rows = Rowset();
	}
	session = runner.ReleaseFirstSession();
	Rowset all;
	for (auto &entry : ordered) {
		AppendRowset(all, std::move(entry.second));
	}
	return all;
}

}  // namespace chunking
}  // namespace xmla
