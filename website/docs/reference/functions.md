---
title: Functions
---

Two table functions, plus the catalog surface `ATTACH` provides. Together they
already exceed what the Windows-only `msolap` extension offers, which provides
one function and no way to ask for metadata at all.

## `xmla_discover`

```sql
xmla_discover(connection, request_type
              [, catalog := ...] [, secret := ...] [, restrictions := ...])
```

Runs an XMLA `Discover` and returns its rowset. Column names and order are the
server's.

```sql
SELECT CUBE_NAME, CUBE_TYPE
FROM xmla_discover('host=h port=2383 secret=ssas', 'MDSCHEMA_CUBES',
                   catalog := 'My Model');
```

`restrictions` is a `MAP`, so the names are data rather than SQL text. Each name
is validated against the XMLA rowset column shape and anything else is
**refused** — an element name cannot be made safe by escaping:

```sql
SELECT COLUMN_NAME, DATA_TYPE
FROM xmla_discover('secret=ssas', 'DBSCHEMA_COLUMNS',
                   catalog := 'My Model',
                   restrictions := MAP {'TABLE_NAME': 'DimProduct'});
```

Useful request types:

| request type | what it answers |
|---|---|
| `DISCOVER_DATASOURCES` | is the instance reachable and who am I |
| `DBSCHEMA_CATALOGS` | which models does this instance hold |
| `DBSCHEMA_TABLES` | tables of a tabular model |
| `DBSCHEMA_COLUMNS` | their columns |
| `MDSCHEMA_CUBES` | "show all cubes" |
| `MDSCHEMA_MEASURES` | measures and their measure groups |
| `MDSCHEMA_DIMENSIONS` | dimensions and cardinalities |
| `MDSCHEMA_HIERARCHIES` | hierarchies per dimension |
| `MDSCHEMA_LEVELS` | levels per hierarchy |

`TMSCHEMA_*` rowsets exist but require **administrator** rights, so a read-only
account cannot call them.

## `xmla_execute`

```sql
xmla_execute(connection, statement [, catalog := ...] [, secret := ...]
             [, types := 'server' | 'text'] [, names := 'short' | 'full']
             [, chunk_column := ...] [, chunk_values := [...]]
             [, chunk_from := ...] [, chunk_to := ...] [, chunk_size := N]
             [, chunk_parallel := N] [, timeout_after := seconds]
             [, chunk_on_error := 'fail' | 'skip'] [, run_id := ...])
```

Sends a read-only analytic statement — DAX for a tabular model, MDX for a cube —
and returns rows. The client asks for `Format=Tabular`, so an MDX cellset is
flattened; see [Cubes and MDX](../cubes.md).

```sql
SELECT * FROM xmla_execute('secret=ssas', 'EVALUATE TOPN(10, Sales)',
                           catalog := 'My Model');
```

The statement is **validated before any connection is opened**. Anything whose
first significant keyword is not `SELECT`, `EVALUATE`, `WITH`, `DEFINE` or `VAR`
is refused as a binder error, and so is a statement batch — a separator followed
by more text is refused even when the first keyword is a query keyword, because
SSMS sends semicolon-separated MDX as a single `Execute`.

### Column types and names

Two optional parameters control how the result is shaped. `xmla_discover`
takes them too.

`types := 'server'` (the default) gives each column the type the response
itself reports: the type declared in the response's schema block, or, for a
column the schema leaves untyped (an MDX measure), the `xsi:type` its values
carry. Nothing is guessed from the values. A column the server calls a string
stays `VARCHAR`, even if it holds only digits. `types := 'text'` returns every
column as `VARCHAR`, exactly as sent.

| Server type | DuckDB type |
|---|---|
| `boolean` | `BOOLEAN` |
| `byte`, `short`, `int`, `long` | `TINYINT`, `SMALLINT`, `INTEGER`, `BIGINT` |
| `unsignedByte` ... `unsignedLong` | `UTINYINT` ... `UBIGINT` |
| `integer` | `HUGEINT` |
| `double`, `float` | `DOUBLE`, `FLOAT` |
| `decimal` | `DECIMAL(38,10)` |
| `dateTime`, `date`, `time` | `TIMESTAMP`, `DATE`, `TIME` |
| `uuid` | `UUID` |
| anything else, or none | `VARCHAR` |

When the values of an untyped column disagree, integers widen to `BIGINT`, mixed
numbers to `DOUBLE`, and anything else falls back to `VARCHAR`. A value that
does not convert to its column's type is an error that names the column.

`names := 'short'` (the default) shortens the names; `names := 'full'` keeps
the server's:

| Server name | Short name |
|---|---|
| `[Dim].[Hierarchy].[Level].[MEMBER_CAPTION]` | `Level` |
| `[Dim].[Hierarchy].[Level].[MEMBER_UNIQUE_NAME]` | `Level_UNIQUE_NAME` |
| `[Measures].[Name]` | `Name` |
| `Table[Column]` | `Column` |

Short names that would collide are qualified with what was in front
(`Dim_Level`, `Table_Column`), then numbered (`Name_2`) if still not unique.

```sql
-- the raw result: all text, the server's own column names
SELECT * FROM xmla_execute('secret=ssas', 'EVALUATE TOPN(10, Sales)',
                           catalog := 'My Model',
                           types := 'text', names := 'full');
```

Columns come back in the order the server declares them, and a column no row has
a value for is still present (all `NULL`).

### Splitting a statement into chunks

A server may cancel a query that runs too long. `chunk_column` makes
`xmla_execute` send the statement several times, each restricted to some values
of one column, and return all the rows as one result.

| Argument | Meaning |
|---|---|
| `chunk_column` | The column to split on: `'Table'[Column]` for a DAX statement, `[Dimension].[Hierarchy]` for MDX. |
| `chunk_values` | The values, in the order to run them. A list of numbers is sent as numbers, a list of dates as dates, anything else as text. Leave it out to use every value the column has. |
| `chunk_from`, `chunk_to` | Inclusive bounds on the values found when `chunk_values` is left out, compared as text. |
| `chunk_size` | Values per query. Default 1. |
| `chunk_parallel` | Queries to run at once, 1 to 16, each on its own connection. Default 1. |
| `timeout_after` | Seconds any one query may take. See below. Works without `chunk_column` too. |
| `chunk_on_error` | `'fail'` (default) ends the statement at the first chunk that fails. `'skip'` records it and carries on. |
| `run_id` | A name for this run, so that `xmla_run_log` can report on it. |

```sql
SELECT * FROM xmla_execute('secret=ssas',
    'EVALUATE SUMMARIZECOLUMNS(''Calendar''[Month Key], ''Shop''[City], "Units", [Units])',
    catalog := 'Sales',
    chunk_column := '''Calendar''[Month Key]',
    chunk_from := '202507', chunk_to := '202603');
```

Write the statement as a normal query with no filter on the chunk column. The
restriction is added for you:

- **DAX:** the table expression after `EVALUATE` is wrapped in
  `CALCULATETABLE(..., 'Table'[Column] IN {values})`. A `DEFINE` block and a
  trailing `ORDER BY` stay where they are. A statement with more than one
  `EVALUATE` is refused.
- **MDX:** the cube in `FROM` is replaced by a subselect over the chunk's
  members. A subselect is not always the same as a filter: a calculated member
  that looks outside the current selection can give a different number, and a
  large cross join that the server handles when a member is written on the axis
  can fail under a subselect ("cannot operate on a set with more than
  4,294,967,296 tuples"). For such a query use the placeholder.
- **Placeholder:** if the statement contains `{{chunk}}`, the values are written
  there and nothing is wrapped: `'Table'[Column] IN {{chunk}}` in DAX, or
  `{{chunk}} ON ROWS` in MDX, where it becomes a set of members.

A list computed in SQL is passed through a variable, because table function
arguments must be constants:

```sql
SET VARIABLE months = (SELECT list(m) FROM my_months);
SELECT * FROM xmla_execute('secret=ssas', '...', chunk_column := 'Calendar[Month Key]',
                           chunk_values := getvariable('months'));
```

Things to know:

- Rows are handed over as each chunk finishes, **in the order chunks finish**,
  which with `chunk_parallel` above 1 is not the order of the values. Add
  `ORDER BY` if the order matters. Memory is bounded by the chunks in flight,
  not by the size of the run.
- Planning the query runs chunks until one returns a result, to learn the
  columns; the rest run when the query executes. So `DESCRIBE` costs one chunk.
- **Column types are fixed by that first chunk.** A type the server declares
  holds for every chunk. A column it leaves untyped, which is every MDX
  measure, is `DOUBLE` unless the first chunk shows it holding something that
  is not a number. A later value that does not fit is an error naming the
  column. `types := 'text'` avoids the question.
- An error from the server on any chunk fails the statement and is not retried.
  The message names the chunk and how long it ran:
  `chunk 202601 failed after 12 s: ...`. A dropped connection is retried once.
- Leaving out `chunk_values` uses every value the column has, including ones
  with no data, each of which costs a query. Blank values are skipped, so rows
  whose chunk column is blank are not returned; list the values explicitly if
  you need them. If no value is found within the bounds it is an error.
- `chunk_from` and `chunk_to` cannot be combined with `chunk_values`.

#### A time limit per query

`timeout_after := 299` stops any single query that has not finished 299 seconds
after it was sent, by closing its connection, which is what makes the server
abandon it. Use it to stay under a server-side limit. It is a limit on the whole
query; the connection's `timeout` option is only a limit on how long the server
may go without sending anything.

What happens next depends on the chunk:

- A chunk of **several** values is run again as two halves, on a new
  connection, and those are halved again if need be. So a `chunk_size` that
  turns out too large costs time, not the run.
- A chunk of **one** value fails the statement:
  `chunk 202601 was stopped at the time limit after 299 s`. Chunking cannot make
  that query fit; the query has to change.
- Without `chunk_column` the statement simply fails.

When a query is stopped at the limit, the server is also asked, from another
connection, to cancel that session by its id. If the server refuses, closing
the connection still stands. `xmla_run_log` shows which happened.

#### Running chunks at once

`chunk_parallel := 4` runs up to four chunks at a time. Each worker logs in on
its own connection and takes the next chunk when it finishes one. A worker
whose result has not been collected yet waits before starting another. The
first failure stops the run, and so does cancelling the statement: waits on the
server are cut short, so both take effect within about a second.

This puts that many queries on the server at once. Start low.

#### Watching a run, and finding what failed

Give the run a name and ask about it, during or after:

```sql
SELECT * FROM xmla_execute('secret=ssas', '...', chunk_column := 'Calendar[Month Key]',
                           chunk_values := ['202601', '202602', '202603'],
                           chunk_on_error := 'skip', run_id := 'load-42');

SELECT * FROM xmla_run_log('load-42');
```

| Column | Meaning |
|---|---|
| `chunk_values` | The values in the chunk. |
| `status` | `queued`, `running`, `done`, `failed`, or `split`: stopped at the time limit and replaced by two smaller chunks, which have rows of their own. |
| `seconds` | How long it ran. |
| `rows` | Rows it returned. |
| `error` | Why it failed. |
| `cancel` | For a chunk stopped at the time limit: `acknowledged`, or `refused: ...`. |

The log lives in the process, so a program that embeds DuckDB can read it from
a second connection while the first is still running the query: that is how to
show progress. The newest 64 runs are kept, and reusing an id replaces the
earlier run. An id nobody has used yet returns no rows.

With `chunk_on_error := 'skip'` the statement succeeds with the rows of the
chunks that worked, and the log's `failed` rows are the values to run again.
If no chunk at all returns a result, the statement fails, since there are no
columns to report.

DuckDB's own progress figure for the query is the share of values dealt with.

## `ATTACH`

```sql
ATTACH '<connection string>' AS <name> (TYPE xmla [, SECRET ...] [, CATALOG ...]);
```

Presents the instance as a database whose schemas are its models. `SHOW ALL
TABLES`, `DESCRIBE` and `SELECT` then work through DuckDB's own commands — the
extension implements none of them.

`ATTACH` contacts nothing: schemas load on first use, so attaching an
unreachable instance succeeds and the first query reports the failure. That is a
deliberate difference from the neighbouring `mssql` extension's eager
validation — an instance powered off between sessions would otherwise make every
`ATTACH` in a script fail, even for a catalog the script never touches.

Known `ATTACH` options are `TYPE`, `SECRET` and `CATALOG`. Anything else is
refused rather than ignored.

## Secrets

```sql
CREATE SECRET <name> (
    TYPE xmla,
    HOST '...', PORT 2383,
    MECHANISM 'ntlm' | 'kerberos' | 'negotiate',
    USER '...', PASSWORD '...', SPN '...'
);
```

An unknown field is refused rather than stored and ignored — a misspelled
`PASSWRD` would otherwise leave the secret silently without one. `PASSWORD` is
redacted in `duckdb_secrets()`.
