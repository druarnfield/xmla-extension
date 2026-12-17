#pragma once

#include "xmla/client.hpp"
#include "xmla/rowset.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <memory>
#include <string>
#include <vector>

namespace xmla {
namespace chunking {

enum class Language { DAX, MDX };

//! How a chunk value is written into a query.
enum class LiteralKind { TEXT, NUMBER, DATE };

//! The column a statement is split on.
struct ChunkColumn {
	Language language = Language::DAX;
	//! DAX: the table. MDX: the dimension.
	std::string table;
	//! DAX: the column. MDX: the hierarchy.
	std::string column;

	//! `'Table'[Column]` or `[Dimension].[Hierarchy]`, escaped.
	std::string Reference() const;
};

//! DAX for a statement that starts EVALUATE, DEFINE or VAR; MDX for SELECT or
//! WITH. Throws ProtocolError for anything else.
Language LanguageOf(const std::string &statement);

//! Parse `'Table'[Column]`, `Table[Column]` or `[Dimension].[Hierarchy]`.
//! Throws ProtocolError for any other shape.
ChunkColumn ParseChunkColumn(const std::string &text);

//! The values of one chunk as query text: a DAX table constructor
//! `{"a", "b"}`, or an MDX set `{[D].[H].&[a], [D].[H].&[b]}`.
//! A NUMBER must look like a number and a DATE like `YYYY-MM-DD` or
//! `YYYY-MM-DD hh:mm:ss`; otherwise ProtocolError.
std::string RenderValues(const ChunkColumn &column, LiteralKind kind, const std::vector<std::string> &values);

//! Split `values` into runs of `size`, in order. The last may be shorter.
std::vector<std::vector<std::string>> GroupValues(const std::vector<std::string> &values, size_t size);

//! Drop empty values and duplicates, sort as text, and keep those within the
//! inclusive bounds. An empty bound is no bound.
std::vector<std::string> SortAndBound(const std::vector<std::string> &values, const std::string &from,
									  const std::string &to);

//! The statement for one chunk. `{{chunk}}` in the statement is replaced by the
//! values; otherwise a DAX statement's table expression is wrapped in
//! CALCULATETABLE and an MDX statement's cube in a subselect. Throws
//! ProtocolError when the statement cannot be wrapped, or when its language is
//! not the column's.
std::string BuildChunkStatement(const std::string &statement, const ChunkColumn &column, LiteralKind kind,
								const std::vector<std::string> &values);

//! The DAX query that lists a column's values.
std::string DiscoveryStatement(const ChunkColumn &column);

//! "chunk 202601" or "chunk 202601 .. 202603 (3 values)".
std::string DescribeChunk(const std::vector<std::string> &values);

//! What ExecuteChunked needs from its caller.
struct ChunkRun {
	//! Opens a new authenticated session: to replace one whose connection
	//! dropped or was closed at the time limit, and one for each extra worker.
	//! Called from worker threads, one call at a time. Must not need anything
	//! that belongs to the calling thread.
	std::function<std::unique_ptr<Session>()> reopen;
	//! Called before every chunk, on the thread that will run it. Throw to
	//! cancel the run.
	std::function<void()> before_chunk;
	//! A connection failure after this many seconds is the connection's own
	//! timeout and is not retried.
	double no_retry_after_seconds = 0;
	//! Stop any one query after this many seconds by closing its connection.
	//! Zero means no limit. A chunk of several values stopped this way is run
	//! again as two halves; a chunk of one value fails the run.
	double timeout_after_seconds = 0;
	//! How many chunks to run at once, each on its own session. Needs `reopen`.
	size_t parallel = 1;
	//! Record a failed chunk and carry on with the rest, instead of ending the
	//! run. What failed is in the run's log. Cancellation still ends the run.
	bool skip_failed = false;
	//! When a query is stopped at the time limit, also ask the server to cancel
	//! it. Costs one small request per login, to learn the session's id.
	bool cancel_on_timeout = false;
	//! Keep this run's log where RunLog::Find can reach it. Empty for no.
	std::string run_id;
};

//! What happened to one chunk of a run.
struct ChunkLogEntry {
	std::vector<std::string> values;
	//! queued, running, done, failed, or split (stopped at the time limit and
	//! replaced by two smaller chunks, which have entries of their own).
	std::string status;
	double seconds = 0;
	uint64_t rows = 0;
	std::string error;
	//! For a chunk stopped at the time limit: "acknowledged" when the server
	//! accepted the request to cancel it, "refused: ..." when it did not, empty
	//! when none was sent.
	std::string cancel;
};

//! The record of one chunked run, readable while the run is still going.
//!
//! A run given a `run_id` is kept in a process-wide registry, newest
//! KEPT_RUNS only, so that a caller in the same process can ask how it is
//! getting on from another connection, and afterwards which chunks to redo.
class RunLog {
public:
	static const size_t KEPT_RUNS = 64;

	//! A new log. Registered under `run_id`, replacing an earlier run of the
	//! same id, unless the id is empty.
	static std::shared_ptr<RunLog> Create(const std::string &run_id);
	//! The log of that run, or null.
	static std::shared_ptr<RunLog> Find(const std::string &run_id);

	size_t Add(const std::vector<std::string> &values, const std::string &status);
	void Update(size_t index, const std::function<void(ChunkLogEntry &)> &change);
	std::vector<ChunkLogEntry> Snapshot() const;

private:
	mutable std::mutex mutex_;
	std::vector<ChunkLogEntry> entries_;
};

//! Runs one statement as several queries and hands back each chunk's rows as
//! it finishes, in the order chunks finish.
//!
//! Chunks run on worker threads, each with its own session. No more than
//! `run.parallel` finished chunks wait to be collected: a worker with a result
//! nobody has taken yet does not start another, so memory is bounded by the
//! chunks in flight and not by the size of the run.
class ChunkRunner {
public:
	ChunkRunner(std::unique_ptr<Session> first, std::string statement, std::string catalog, ChunkColumn column,
				LiteralKind kind, const std::vector<std::vector<std::string>> &groups, ChunkRun run);
	//! Stops the run and waits for its workers.
	~ChunkRunner();

	//! Run chunks on the calling thread until one has produced rows, or none is
	//! left. For a caller that must see a result's columns before it can start
	//! consuming. Throws the run's failure.
	void Prime();
	//! Start the workers. Idempotent.
	void Start();
	//! The next finished chunk's rows; `position` is where its first value sits
	//! in the list the run was given. False when every chunk has been handed
	//! out. Blocks while chunks are running, calling `poll` a few times a second
	//! so the caller can cancel by throwing. Throws the run's failure.
	bool Next(Rowset &out, size_t *position, const std::function<void()> &poll);
	//! End the run now: no new chunk starts and waits on the server are cut short.
	void Stop();
	//! The share of values dealt with so far, 0 to 1.
	double Progress() const;
	//! The session given at construction, once the run is over. May be null.
	std::unique_ptr<Session> ReleaseFirstSession();

private:
	struct Range {
		size_t begin = 0;
		size_t end = 0;
		size_t log_index = 0;
	};
	void Work(std::unique_ptr<Session> &mine, bool until_result);
	void RunRange(std::unique_ptr<Session> &mine, const Range &range);
	void Reopen(std::unique_ptr<Session> &mine);

	const std::string statement_;
	const std::string catalog_;
	const ChunkColumn column_;
	const LiteralKind kind_;
	const ChunkRun run_;
	std::vector<std::string> values_;
	std::shared_ptr<RunLog> log_;
	std::unique_ptr<Session> first_;
	std::shared_ptr<std::atomic<bool>> abort_;
	std::atomic<bool> stopping_;
	std::atomic<size_t> done_values_;
	size_t cap_ = 1;

	std::mutex mutex_;
	std::condition_variable wake_;
	std::deque<Range> queue_;
	std::deque<std::pair<size_t, Rowset>> results_;
	size_t active_ = 0;
	size_t workers_ = 0;
	bool started_ = false;
	bool stop_ = false;
	std::exception_ptr error_;
	//! Logins are made one at a time: the security library underneath has
	//! never been asked to run several at once.
	std::mutex open_mutex_;
	std::vector<std::thread> threads_;
};

//! Run a statement in chunks and return all the rows together, in the order of
//! the groups. `session` runs chunks and is given back, possibly replaced or
//! null. For a caller that wants the whole result at once; see ChunkRunner.
Rowset ExecuteChunked(std::unique_ptr<Session> &session, const std::string &statement, const std::string &catalog,
					  const ChunkColumn &column, LiteralKind kind,
					  const std::vector<std::vector<std::string>> &groups, const ChunkRun &run);

}  // namespace chunking
}  // namespace xmla
