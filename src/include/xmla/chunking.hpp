#pragma once

#include "xmla/client.hpp"
#include "xmla/rowset.hpp"

#include <functional>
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
};

//! Run one statement as several queries, one per group of values, and return
//! the rows of all of them in the order of the groups. `session` runs chunks on
//! the calling thread; with run.parallel above 1, further sessions run others
//! at the same time. A connection failure is retried once on a new session. A
//! chunk stopped at the time limit is split, see ChunkRun. The first failure
//! stops the run and is rethrown as the same error class with the chunk and its
//! running time in front of the message.
Rowset ExecuteChunked(std::unique_ptr<Session> &session, const std::string &statement, const std::string &catalog,
					  const ChunkColumn &column, LiteralKind kind,
					  const std::vector<std::vector<std::string>> &groups, const ChunkRun &run);

}  // namespace chunking
}  // namespace xmla
