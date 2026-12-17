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

//! "chunk 2 of 9 (202601)" or "chunk 2 of 9 (202601 .. 202603)".
std::string DescribeChunk(size_t index, size_t total, const std::vector<std::string> &values);

//! What ExecuteChunked needs from its caller.
struct ChunkRun {
	//! Opens a new authenticated session, to replace one whose connection dropped.
	std::function<std::unique_ptr<Session>()> reopen;
	//! Called before every chunk. Throw to cancel the run.
	std::function<void()> before_chunk;
	//! A connection failure after this many seconds is a timeout and is not retried.
	double no_retry_after_seconds = 0;
};

//! Run one statement as several queries on `session`, one per group of values,
//! and return the rows of all of them. A connection failure is retried once on
//! a new session, which replaces `session`. Any failure is rethrown as the same
//! error class with the chunk and its running time in front of the message.
Rowset ExecuteChunked(std::unique_ptr<Session> &session, const std::string &statement, const std::string &catalog,
					  const ChunkColumn &column, LiteralKind kind,
					  const std::vector<std::vector<std::string>> &groups, const ChunkRun &run);

}  // namespace chunking
}  // namespace xmla
