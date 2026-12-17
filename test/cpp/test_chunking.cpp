#include "fake_server.hpp"
#include "harness.hpp"
#include "xmla/chunking.hpp"
#include "xmla/errors.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

using namespace xmla;
using namespace xmla::chunking;

static ChunkColumn Dax() {
	return ParseChunkColumn("'Calendar'[Month Key]");
}
static ChunkColumn Mdx() {
	return ParseChunkColumn("[Calendar].[Month Key]");
}
static bool Has(const std::string &text, const std::string &part) {
	return text.find(part) != std::string::npos;
}

TEST_CASE("chunk_column: both shapes parse, anything else is refused") {
	const ChunkColumn a = ParseChunkColumn("'Order Lines'[Qty]");
	REQUIRE(a.language == Language::DAX);
	REQUIRE_EQ(a.table, std::string("Order Lines"));
	REQUIRE_EQ(a.column, std::string("Qty"));
	REQUIRE_EQ(a.Reference(), std::string("'Order Lines'[Qty]"));
	REQUIRE_EQ(ParseChunkColumn(" Shop[City] ").Reference(), std::string("'Shop'[City]"));
	REQUIRE_EQ(ParseChunkColumn("'It''s'[A]]B]").Reference(), std::string("'It''s'[A]]B]"));
	const ChunkColumn m = ParseChunkColumn("[Calendar].[Month Key]");
	REQUIRE(m.language == Language::MDX);
	REQUIRE_EQ(m.Reference(), std::string("[Calendar].[Month Key]"));
	REQUIRE_THROWS_EXACTLY(ProtocolError, ParseChunkColumn(""));
	REQUIRE_THROWS_EXACTLY(ProtocolError, ParseChunkColumn("Shop"));
	REQUIRE_THROWS_EXACTLY(ProtocolError, ParseChunkColumn("[Calendar]"));
	REQUIRE_THROWS_EXACTLY(ProtocolError, ParseChunkColumn("[A].[B].[C]"));
	REQUIRE_THROWS_EXACTLY(ProtocolError, ParseChunkColumn("Shop[City] = 1"));
	REQUIRE_THROWS_EXACTLY(ProtocolError, ParseChunkColumn("Shop[City]) , UPDATE"));
}

TEST_CASE("values render per language and kind, escaped") {
	REQUIRE_EQ(RenderValues(Dax(), LiteralKind::TEXT, {"a", "say \"hi\""}), std::string("{\"a\", \"say \"\"hi\"\"\"}"));
	REQUIRE_EQ(RenderValues(Dax(), LiteralKind::NUMBER, {"202601", "-1.5e3"}), std::string("{202601, -1.5e3}"));
	REQUIRE_EQ(RenderValues(Dax(), LiteralKind::DATE, {"2026-03-01"}),
			   std::string("{(DATE(2026, 3, 1) + TIME(0, 0, 0))}"));
	REQUIRE_EQ(RenderValues(Dax(), LiteralKind::DATE, {"2026-03-01 13:05:09"}),
			   std::string("{(DATE(2026, 3, 1) + TIME(13, 5, 9))}"));
	REQUIRE_EQ(RenderValues(Mdx(), LiteralKind::TEXT, {"a", "b]c"}),
			   std::string("{[Calendar].[Month Key].&[a], [Calendar].[Month Key].&[b]]c]}"));
	REQUIRE_EQ(RenderValues(Mdx(), LiteralKind::DATE, {"2026-03-01"}),
			   std::string("{[Calendar].[Month Key].&[2026-03-01T00:00:00]}"));
	REQUIRE_THROWS_EXACTLY(ProtocolError, RenderValues(Dax(), LiteralKind::NUMBER, {"1) , x"}));
	REQUIRE_THROWS_EXACTLY(ProtocolError, RenderValues(Dax(), LiteralKind::NUMBER, {""}));
	REQUIRE_THROWS_EXACTLY(ProtocolError, RenderValues(Dax(), LiteralKind::DATE, {"March"}));
	REQUIRE_THROWS_EXACTLY(ProtocolError, RenderValues(Mdx(), LiteralKind::DATE, {"2026-13-01"}));
}

TEST_CASE("values group in order, and the last group may be short") {
	const auto g = GroupValues({"1", "2", "3", "4", "5"}, 2);
	REQUIRE_EQ(g.size(), 3u);
	REQUIRE_EQ(g[0].size(), 2u);
	REQUIRE_EQ(g[2].size(), 1u);
	REQUIRE_EQ(g[2][0], std::string("5"));
	REQUIRE_EQ(GroupValues({}, 3).size(), 0u);
	REQUIRE_EQ(GroupValues({"1", "2"}, 0).size(), 2u);
}

TEST_CASE("discovered values are sorted, de-duplicated, and cut by inclusive bounds") {
	const std::vector<std::string> v = {"202603", "", "202601", "202602", "202601", "202604"};
	REQUIRE(SortAndBound(v, "", "") == std::vector<std::string>({"202601", "202602", "202603", "202604"}));
	REQUIRE(SortAndBound(v, "202602", "202603") == std::vector<std::string>({"202602", "202603"}));
	REQUIRE(SortAndBound(v, "202603", "") == std::vector<std::string>({"202603", "202604"}));
	REQUIRE(SortAndBound(v, "", "202512").empty());
}

TEST_CASE("a placeholder is replaced everywhere and nothing else changes") {
	const std::string dax = BuildChunkStatement("EVALUATE FILTER(T, T[k] IN {{chunk}}) -- {{chunk}}", Dax(),
												LiteralKind::NUMBER, {"1", "2"});
	REQUIRE_EQ(dax, std::string("EVALUATE FILTER(T, T[k] IN {1, 2}) -- {1, 2}"));
	const std::string mdx =
		BuildChunkStatement("SELECT {} ON 0, {{chunk}} ON 1 FROM [Sales]", Mdx(), LiteralKind::TEXT, {"a"});
	REQUIRE_EQ(mdx, std::string("SELECT {} ON 0, {[Calendar].[Month Key].&[a]} ON 1 FROM [Sales]"));
}

TEST_CASE("DAX: the table expression is wrapped, and what surrounds it stays put") {
	const std::string plain = BuildChunkStatement("EVALUATE Shop", Dax(), LiteralKind::TEXT, {"a"});
	REQUIRE_EQ(plain, std::string("EVALUATE CALCULATETABLE(\nShop\n, 'Calendar'[Month Key] IN {\"a\"}\n)\n"));

	const std::string full = BuildChunkStatement(
		"DEFINE MEASURE Shop[m] = 1\nEVALUATE SUMMARIZECOLUMNS(Shop[City], \"m\", [m]) ORDER BY Shop[City] START AT \"B\";",
		Dax(), LiteralKind::NUMBER, {"7"});
	REQUIRE(Has(full, "DEFINE MEASURE Shop[m] = 1\nEVALUATE CALCULATETABLE(\nSUMMARIZECOLUMNS(Shop[City], \"m\", [m])\n, "
					  "'Calendar'[Month Key] IN {7}\n)\nORDER BY Shop[City] START AT \"B\";"));
}

TEST_CASE("DAX: keywords inside strings, names, comments and parentheses are not keywords") {
	const std::string s = BuildChunkStatement(
		"EVALUATE FILTER('order by'[evaluate], [Start] = \"EVALUATE x ORDER BY\") /* ORDER BY */ -- START AT\n", Dax(),
		LiteralKind::TEXT, {"a"});
	REQUIRE(Has(s, "CALCULATETABLE(\nFILTER('order by'[evaluate], [Start] = \"EVALUATE x ORDER BY\") /* ORDER BY */ "
				   "-- START AT\n, 'Calendar'[Month Key] IN {\"a\"}\n)"));
	const std::string nested =
		BuildChunkStatement("EVALUATE TOPN(3, Shop, Shop[City]) ORDER BY Shop[City]", Dax(), LiteralKind::TEXT, {"a"});
	REQUIRE(Has(nested, "\nTOPN(3, Shop, Shop[City])\n"));
	REQUIRE(Has(nested, ")\nORDER BY Shop[City]"));
}

TEST_CASE("DAX: a statement that cannot be wrapped is refused, and says what to do") {
	REQUIRE_THROWS_EXACTLY(ProtocolError,
						   BuildChunkStatement("EVALUATE A EVALUATE B", Dax(), LiteralKind::TEXT, {"a"}));
	REQUIRE_THROWS_EXACTLY(ProtocolError, BuildChunkStatement("DEFINE VAR x = 1", Dax(), LiteralKind::TEXT, {"a"}));
	try {
		BuildChunkStatement("EVALUATE A EVALUATE B", Dax(), LiteralKind::TEXT, {"a"});
		REQUIRE(false);
	} catch (const ProtocolError &e) {
		REQUIRE(Has(e.what(), "{{chunk}}"));
	}
}

TEST_CASE("MDX: the cube is replaced by a subselect") {
	const std::string set = "{[Calendar].[Month Key].&[a]}";
	REQUIRE_EQ(BuildChunkStatement("SELECT {[Measures].[Units]} ON 0 FROM [Sales]", Mdx(), LiteralKind::TEXT, {"a"}),
			   "SELECT {[Measures].[Units]} ON 0 FROM (SELECT " + set + " ON 0 FROM [Sales])");
	REQUIRE_EQ(BuildChunkStatement("WITH MEMBER [Measures].[x] AS 'from' SELECT {[Measures].[x]} ON 0 FROM /* from */ "
								   "[Sales] WHERE ([Shop].[City].&[Leeds])",
								   Mdx(), LiteralKind::TEXT, {"a"}),
			   "WITH MEMBER [Measures].[x] AS 'from' SELECT {[Measures].[x]} ON 0 FROM /* from */ (SELECT " + set +
				   " ON 0 FROM [Sales]) WHERE ([Shop].[City].&[Leeds])");
	REQUIRE_EQ(BuildChunkStatement("SELECT {} ON 0 FROM (SELECT {[Shop].[City].&[Leeds]} ON 0 FROM [Sales]) WHERE (x)",
								   Mdx(), LiteralKind::TEXT, {"a"}),
			   "SELECT {} ON 0 FROM (SELECT " + set +
				   " ON 0 FROM (SELECT {[Shop].[City].&[Leeds]} ON 0 FROM [Sales])) WHERE (x)");
	REQUIRE_EQ(BuildChunkStatement("SELECT {} ON 0 FROM Sales", Mdx(), LiteralKind::TEXT, {"a"}),
			   "SELECT {} ON 0 FROM (SELECT " + set + " ON 0 FROM Sales)");
	REQUIRE_THROWS_EXACTLY(ProtocolError, BuildChunkStatement("SELECT {} ON 0", Mdx(), LiteralKind::TEXT, {"a"}));
}

TEST_CASE("the column's language must be the statement's") {
	REQUIRE_THROWS_EXACTLY(ProtocolError, BuildChunkStatement("EVALUATE Shop", Mdx(), LiteralKind::TEXT, {"a"}));
	REQUIRE_THROWS_EXACTLY(ProtocolError,
						   BuildChunkStatement("SELECT {} ON 0 FROM [Sales]", Dax(), LiteralKind::TEXT, {"a"}));
	REQUIRE_THROWS_EXACTLY(ProtocolError, LanguageOf("UPDATE CUBE"));
	REQUIRE(LanguageOf("  -- note\n evaluate T") == Language::DAX);
	REQUIRE(LanguageOf("WITH SET x AS {} SELECT x ON 0 FROM [c]") == Language::MDX);
}

TEST_CASE("a chunk is described by its first and last value") {
	REQUIRE_EQ(DescribeChunk({"202601"}), std::string("chunk 202601"));
	REQUIRE_EQ(DescribeChunk({"a", "b", "c"}), std::string("chunk a .. c (3 values)"));
}

TEST_CASE("discovery asks for the column's values") {
	REQUIRE_EQ(DiscoveryStatement(Dax()), std::string("EVALUATE VALUES('Calendar'[Month Key])"));
}

// ---- rowsets from several chunks ----

static std::string Doc(const std::string &rows) {
	return "<Envelope><Body><ExecuteResponse><return>"
		   "<root xmlns=\"urn:schemas-microsoft-com:xml-analysis:rowset\" "
		   "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"><Session SessionId=\"SID-1\"/>" +
		   rows + "</root></return></ExecuteResponse></Body></Envelope>";
}

TEST_CASE("rowsets append by column name, and a type widens across them") {
	Rowset a = ParseRowset(Doc("<row><City>Leeds</City><Units xsi:type=\"xsd:int\">4</Units></row>"));
	Rowset b = ParseRowset(Doc("<row><Units xsi:type=\"xsd:double\">2.5</Units><Extra>x</Extra><City>York</City></row>"
							   "<row><City>Hull</City></row>"));
	AppendRowset(a, std::move(b));
	REQUIRE_EQ(a.size(), 3u);
	REQUIRE(a.columns == std::vector<std::string>({"City", "Units", "Extra"}));
	REQUIRE_EQ(a.column_types[1], std::string("double"));
	REQUIRE_EQ(a.Row(1).At("City"), std::string("York"));
	REQUIRE_EQ(a.Row(1).At("Units"), std::string("2.5"));
	REQUIRE_EQ(a.Row(1).At("Extra"), std::string("x"));
	REQUIRE_EQ(a.Row(2).At("City"), std::string("Hull"));
	REQUIRE(!a.Row(0).Has("Extra"));

	Rowset empty;
	AppendRowset(empty, ParseRowset(Doc("<row><City>Leeds</City></row>")));
	REQUIRE_EQ(empty.size(), 1u);
	REQUIRE_EQ(empty.columns.size(), 1u);
}

// ---- the chunk loop against a scripted server ----

static const char *kAuth =
	"<Envelope><Body><AuthenticateResponse "
	"xmlns=\"http://schemas.microsoft.com/analysisservices/2003/ext\">"
	"<SspiHandshake>AQID</SspiHandshake></AuthenticateResponse></Body></Envelope>";

static ConnectionTarget Target() {
	ConnectionTarget t;
	t.host = "instance.invalid";
	t.port = 2383;
	return t;
}

//! A session whose server answers each Execute with the next of `responses`.
static std::unique_ptr<Session> Scripted(const std::vector<std::string> &responses) {
	auto chan = std::make_shared<BytesChannel>();
	chan->Queue(PlainResponseWire(kAuth, 0));
	FakeSealProvider server_side(16, 2888);
	for (const auto &r : responses) {
		chan->Queue(SealedResponseWire(server_side, r, 0));
	}
	std::unique_ptr<Session> session(new Session(Target(), Credential()));
	session->Open(chan, std::unique_ptr<GssContext>(new FakeGssContext(1, 16, 2888)));
	return session;
}

static const char *kFault = "<Envelope><Body><Fault><faultcode>XMLAnalysisError</faultcode>"
							"<faultstring>The operation was cancelled.</faultstring></Fault></Body></Envelope>";

TEST_CASE("chunks run in order on one session and their rows are combined") {
	auto session = Scripted({Doc("<row><City>Leeds</City></row>"), Doc(""), Doc("<row><City>York</City></row>")});
	int before = 0;
	ChunkRun run;
	run.before_chunk = [&before]() { before++; };
	const Rowset rs = ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT,
									 GroupValues({"a", "b", "c"}, 1), run);
	REQUIRE_EQ(rs.size(), 2u);
	REQUIRE_EQ(rs.Row(0).At("City"), std::string("Leeds"));
	REQUIRE_EQ(rs.Row(1).At("City"), std::string("York"));
	REQUIRE_EQ(before, 3);
}

TEST_CASE("a server error on a chunk fails the run, names the chunk, and is not retried") {
	auto session = Scripted({Doc("<row><City>Leeds</City></row>"), kFault});
	int reopened = 0;
	ChunkRun run;
	run.reopen = [&reopened]() {
		reopened++;
		return Scripted({});
	};
	try {
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"202601", "202602"}, 1),
					   run);
		REQUIRE(false);
	} catch (const ServerError &e) {
		REQUIRE(Has(e.what(), "chunk 202602 failed after "));
		REQUIRE(Has(e.what(), "The operation was cancelled."));
	}
	REQUIRE_EQ(reopened, 0);
}

TEST_CASE("a dropped connection is retried once on a new session") {
	// The first server answers chunk 1 and then goes away.
	auto session = Scripted({Doc("<row><City>Leeds</City></row>")});
	int reopened = 0;
	ChunkRun run;
	run.reopen = [&reopened]() {
		reopened++;
		return Scripted({Doc("<row><City>York</City></row>")});
	};
	const Rowset rs =
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"a", "b"}, 1), run);
	REQUIRE_EQ(rs.size(), 2u);
	REQUIRE_EQ(rs.Row(1).At("City"), std::string("York"));
	REQUIRE_EQ(reopened, 1);
}

TEST_CASE("a second dropped connection on the same chunk fails the run") {
	auto session = Scripted({});
	int reopened = 0;
	ChunkRun run;
	run.reopen = [&reopened]() {
		reopened++;
		return Scripted({});
	};
	try {
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"a"}, 1), run);
		REQUIRE(false);
	} catch (const ConnectionError &e) {
		REQUIRE(Has(e.what(), "chunk a failed after "));
	}
	REQUIRE_EQ(reopened, 1);
}

TEST_CASE("before_chunk can cancel the run") {
	auto session = Scripted({Doc("<row><City>Leeds</City></row>")});
	ChunkRun run;
	int calls = 0;
	run.before_chunk = [&calls]() {
		if (++calls == 2) {
			throw std::runtime_error("cancelled");
		}
	};
	bool cancelled = false;
	try {
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"a", "b"}, 1), run);
	} catch (const std::runtime_error &e) {
		cancelled = std::string(e.what()) == "cancelled";
	}
	REQUIRE(cancelled);
}

// ---- the time limit, splitting, and parallel workers ----

//! A channel that, once its recorded bytes are used up, behaves like a socket
//! whose deadline passed.
class TimingOutChannel : public BytesChannel {
public:
	Bytes Recv(size_t size) override {
		if (unread() == 0) {
			throw TimeoutError("the query ran past its time limit and the connection was closed to stop it");
		}
		return BytesChannel::Recv(size);
	}
};

//! A session that answers `responses` and then times out.
static std::unique_ptr<Session> ScriptedThenTimeout(const std::vector<std::string> &responses) {
	auto chan = std::make_shared<TimingOutChannel>();
	chan->Queue(PlainResponseWire(kAuth, 0));
	FakeSealProvider server_side(16, 2888);
	for (const auto &r : responses) {
		chan->Queue(SealedResponseWire(server_side, r, 0));
	}
	std::unique_ptr<Session> session(new Session(Target(), Credential()));
	session->Open(chan, std::unique_ptr<GssContext>(new FakeGssContext(1, 16, 2888)));
	return session;
}

TEST_CASE("the time limit is set on the channel for a query and cleared after it") {
	auto chan = std::make_shared<BytesChannel>();
	chan->Queue(PlainResponseWire(kAuth, 0));
	FakeSealProvider server_side(16, 2888);
	chan->Queue(SealedResponseWire(server_side, Doc("<row><City>Leeds</City></row>"), 0));
	Session session(Target(), Credential());
	session.Open(chan, std::unique_ptr<GssContext>(new FakeGssContext(1, 16, 2888)));
	REQUIRE_EQ(chan->deadline_seconds(), 0.0);
	session.SetQueryTimeout(299);
	session.Execute("EVALUATE Shop");
	REQUIRE_EQ(chan->deadline_seconds(), 0.0);
}

TEST_CASE("a chunk of several values stopped at the time limit is run again as two halves") {
	// The first server never answers the three-value chunk. The replacement
	// answers the halves: {a} and then {b, c}.
	auto session = ScriptedThenTimeout({});
	int reopened = 0;
	ChunkRun run;
	run.timeout_after_seconds = 299;
	run.reopen = [&reopened]() {
		reopened++;
		return Scripted({Doc("<row><City>Leeds</City></row>"), Doc("<row><City>York</City></row>")});
	};
	const Rowset rs =
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"a", "b", "c"}, 3), run);
	REQUIRE_EQ(rs.size(), 2u);
	REQUIRE_EQ(rs.Row(0).At("City"), std::string("Leeds"));
	REQUIRE_EQ(rs.Row(1).At("City"), std::string("York"));
	REQUIRE_EQ(reopened, 1);
}

TEST_CASE("a single value stopped at the time limit fails the run and is not retried") {
	auto session = ScriptedThenTimeout({});
	int reopened = 0;
	ChunkRun run;
	run.reopen = [&reopened]() {
		reopened++;
		return Scripted({});
	};
	try {
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"202601"}, 1), run);
		REQUIRE(false);
	} catch (const TimeoutError &e) {
		REQUIRE(Has(e.what(), "chunk 202601 was stopped at the time limit after "));
	}
	REQUIRE_EQ(reopened, 0);
}

TEST_CASE("splitting goes all the way down to the value that is too slow") {
	// {a, b} times out, then {a} answers and {b} times out on its own.
	auto session = ScriptedThenTimeout({});
	ChunkRun run;
	run.reopen = []() { return ScriptedThenTimeout({Doc("<row><City>Leeds</City></row>")}); };
	try {
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT, GroupValues({"a", "b"}, 2), run);
		REQUIRE(false);
	} catch (const TimeoutError &e) {
		REQUIRE(Has(e.what(), "chunk b was stopped at the time limit"));
	}
}

TEST_CASE("parallel workers each use their own session and every chunk is run once") {
	const std::string one = Doc("<row><City>Leeds</City></row>");
	const std::vector<std::string> plenty(8, one);
	for (int round = 0; round < 20; round++) {
		auto session = Scripted(plenty);
		std::atomic<int> reopened(0);
		std::atomic<int> started(0);
		ChunkRun run;
		run.parallel = 4;
		run.reopen = [&reopened, &plenty]() {
			reopened++;
			return Scripted(plenty);
		};
		run.before_chunk = [&started]() { started++; };
		const Rowset rs = ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT,
										 GroupValues({"a", "b", "c", "d", "e", "f", "g", "h"}, 1), run);
		REQUIRE_EQ(rs.size(), 8u);
		REQUIRE_EQ(started.load(), 8);
		REQUIRE(reopened.load() <= 3);
	}
}

TEST_CASE("with parallel workers the first failure stops the run and is the one reported") {
	const std::string one = Doc("<row><City>Leeds</City></row>");
	auto session = Scripted({one, kFault});
	ChunkRun run;
	run.parallel = 3;
	run.reopen = [&one]() { return Scripted({one, one, one, one, one, one}); };
	bool failed = false;
	try {
		ExecuteChunked(session, "EVALUATE Shop", "", Dax(), LiteralKind::TEXT,
					   GroupValues({"a", "b", "c", "d", "e", "f"}, 1), run);
	} catch (const ServerError &e) {
		failed = Has(e.what(), "The operation was cancelled.");
	}
	REQUIRE(failed);
}
