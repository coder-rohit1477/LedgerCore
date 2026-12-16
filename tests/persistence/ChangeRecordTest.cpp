// Change records: the write-ahead log's payloads, one snapshot-format
// record per change (see ChangeRecord.h). What matters:
//   - each kind of change has one exact, stable text (golden strings);
//   - applying a change's record to a copy of the state the change was
//     made to reproduces the change exactly -- checked by making a series
//     of changes directly to one session while applying their records to
//     a second, then comparing the two sessions' snapshots;
//   - applyChange() rejects anything but exactly one well-formed change,
//     and changes nothing when it rejects;
//   - a change the format cannot represent is refused when encoded,
//     before anything could have been logged.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "ledgercore/closing/ClosingEngine.h"
#include "ledgercore/computed/ComputedAccountRegistry.h"
#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/LedgerExceptions.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"

#include "ChangeRecord.h"
#include "SnapshotStream.h"

namespace {

using ledgercore::computed::ComputedAccountRegistry;
using ledgercore::domain::Account;
using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountType;
using ledgercore::domain::ChartOfAccounts;
using ledgercore::domain::Currency;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::domain::Period;
using ledgercore::formula::ComputedAccountName;
using ledgercore::ledger::IdempotencyKey;
using ledgercore::ledger::Ledger;
using ledgercore::ledger::PostingId;
using ledgercore::ledger::PostingMetadata;
using ledgercore::persistence::PersistenceException;
using ledgercore::persistence::PersistenceFormatException;
namespace detail = ledgercore::persistence::detail;

std::chrono::system_clock::time_point at(std::int64_t epochSeconds) {
    return std::chrono::system_clock::time_point{} + std::chrono::seconds(epochSeconds);
}

constexpr std::int64_t kJan1st2026 = 1767225600;
constexpr std::int64_t kDay = 86400;

Money usd(std::int64_t cents) {
    return Money::ofMinorUnits(cents, Currency("USD"));
}

std::string encodeEntry(const JournalEntry& entry, const ChartOfAccounts& chart,
                        const PostingMetadata& metadata = PostingMetadata{}) {
    return detail::encodeJournalEntry(entry, metadata, chart);
}

PostingMetadata metadata(std::optional<std::string> key, std::optional<std::uint64_t> reverses) {
    PostingMetadata result;
    if (key.has_value()) {
        result.idempotencyKey = IdempotencyKey(*key);
    }
    if (reverses.has_value()) {
        result.reverses = PostingId(*reverses);
    }
    return result;
}

struct Session {
    ChartOfAccounts chart;
    Ledger ledger{Currency("USD")};
    ComputedAccountRegistry computed;

    std::string snapshot() const {
        std::ostringstream out;
        detail::writeSnapshot(out, chart, ledger, computed);
        return out.str();
    }

    void apply(const std::string& record) { detail::applyChange(record, chart, ledger, computed); }

    const Account& account(const std::string& code) const { return *chart.findByCode(AccountCode(code)); }
};

// ---------------------------------------------------------------------
// The exact text of each kind of change
// ---------------------------------------------------------------------

TEST(ChangeRecordTest, EachKindOfChangeHasOneExactText) {
    Session s;
    s.chart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    s.chart.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);

    EXPECT_EQ(detail::encodeRootAccount(AccountCode("1000"), "Cash \"main\" \\ box", AccountType::Asset),
              "ACCOUNT ROOT 1000 Asset \"Cash \\\"main\\\" \\\\ box\"\n");
    EXPECT_EQ(detail::encodeChildAccount(AccountCode("1000"), AccountCode("1010"), "Till\none"),
              "ACCOUNT CHILD 1000 1010 \"Till\\none\"\n");
    EXPECT_EQ(encodeEntry(
                  JournalEntry::create(at(kJan1st2026), "Sale",
                                       {JournalEntryLine::debit(s.account("1000").id(), usd(1234)),
                                        JournalEntryLine::credit(s.account("4000").id(), usd(1234))}),
                  s.chart),
              "ENTRY 1767225600000000000 \"Sale\"\n"
              "  DEBIT 1000 1234\n"
              "  CREDIT 4000 1234\n");
    const JournalEntry reversal = JournalEntry::create(at(kJan1st2026), "Undo",
                                                       {JournalEntryLine::credit(s.account("1000").id(), usd(1234)),
                                                        JournalEntryLine::debit(s.account("4000").id(), usd(1234))});
    EXPECT_EQ(encodeEntry(reversal, s.chart, metadata("refund:7", std::nullopt)),
              "ENTRY 1767225600000000000 \"Undo\" KEY refund:7\n"
              "  CREDIT 1000 1234\n"
              "  DEBIT 4000 1234\n");
    EXPECT_EQ(encodeEntry(reversal, s.chart, metadata(std::nullopt, 12)),
              "ENTRY 1767225600000000000 \"Undo\" REVERSES 12\n"
              "  CREDIT 1000 1234\n"
              "  DEBIT 4000 1234\n");
    EXPECT_EQ(encodeEntry(reversal, s.chart, metadata("refund:7", 12)),
              "ENTRY 1767225600000000000 \"Undo\" KEY refund:7 REVERSES 12\n"
              "  CREDIT 1000 1234\n"
              "  DEBIT 4000 1234\n");
    const Period january(at(kJan1st2026), at(kJan1st2026 + 31 * kDay));
    EXPECT_EQ(detail::encodeDefinePeriod(january), "DEFINE-PERIOD 1767225600000000000 1769904000000000000\n");
    EXPECT_EQ(detail::encodeClosePeriod(january), "CLOSE-PERIOD 1767225600000000000 1769904000000000000\n");
    EXPECT_EQ(detail::encodeComputedDefinition(ComputedAccountName("Gross"), "#4000 * \"2\""),
              "COMPUTED Gross \"#4000 * \\\"2\\\"\"\n");
}

// ---------------------------------------------------------------------
// Replaying a change reproduces it
// ---------------------------------------------------------------------

// Makes each change to `live` the way a logged session will -- encode
// first, against the state before the change -- and applies the record to
// `replayed`; after every change the two must save identically.
class ChangeRecordReplayTest : public ::testing::Test {
protected:
    void change(const std::string& record, const std::function<void()>& makeChangeLive) {
        makeChangeLive();
        replayed_.apply(record);
        ASSERT_EQ(replayed_.snapshot(), live_.snapshot()) << "after replaying:\n" << record;
    }

    void addRoot(const std::string& code, const std::string& name, AccountType type) {
        change(detail::encodeRootAccount(AccountCode(code), name, type),
               [&] { live_.chart.addRootAccount(AccountCode(code), name, type); });
    }

    void addChild(const std::string& parent, const std::string& code, const std::string& name) {
        change(detail::encodeChildAccount(AccountCode(parent), AccountCode(code), name), [&] {
            ledgercore::posting::addChildAccount(live_.chart, live_.ledger,
                                                 *live_.chart.findByCode(AccountCode(parent)), AccountCode(code), name);
        });
    }

    void post(const JournalEntry& entry, const PostingMetadata& metadata = PostingMetadata{}) {
        change(encodeEntry(entry, live_.chart, metadata),
               [&] { ledgercore::posting::post(entry, metadata, live_.chart, live_.ledger); });
    }

    JournalEntry entry(std::int64_t day, const std::string& description,
                       const std::vector<std::pair<std::string, std::int64_t>>& lines) const {
        std::vector<JournalEntryLine> built;
        for (const auto& [code, cents] : lines) {
            const auto id = live_.account(code).id();
            built.push_back(cents > 0 ? JournalEntryLine::debit(id, usd(cents)) : JournalEntryLine::credit(id, usd(-cents)));
        }
        return JournalEntry::create(at(kJan1st2026 + day * kDay), description, std::move(built));
    }

    Session live_;
    Session replayed_;
};

TEST_F(ChangeRecordReplayTest, EveryKindOfChangeReplaysExactly) {
    addRoot("1000", "Assets", AccountType::Asset);
    addChild("1000", "1010", "Cash \"main\" \\ box");
    addChild("1010", "1011", "Till\none");
    addRoot("2000", "Payables", AccountType::Liability);
    addRoot("3000", "Retained earnings", AccountType::Equity);
    addRoot("4000", "Sales", AccountType::Revenue);
    addRoot("5000", "Rent", AccountType::Expense);

    const Period january(at(kJan1st2026), at(kJan1st2026 + 31 * kDay));
    const Period february(at(kJan1st2026 + 31 * kDay), at(kJan1st2026 + 59 * kDay));
    change(detail::encodeDefinePeriod(february), [&] { live_.ledger.defineAccountingPeriod(february); });
    change(detail::encodeDefinePeriod(january), [&] { live_.ledger.defineAccountingPeriod(january); });

    post(entry(4, "Sale \"quoted\"\nsecond line", {{"1011", 50000}, {"4000", -50000}}));
    post(entry(9, "Rent", {{"5000", 20000}, {"2000", -12000}, {"1011", -8000}}));

    const ledgercore::closing::ClosingPlan plan = ledgercore::closing::planClosing(
        live_.chart, live_.ledger, live_.account("3000").id(), at(kJan1st2026 + 31 * kDay));
    post(plan.entry);
    change(detail::encodeClosePeriod(january), [&] { live_.ledger.closeAccountingPeriod(january); });

    post(entry(40, "After the close", {{"1011", 100}, {"4000", -100}}), metadata("order-1", std::nullopt));
    post(ledgercore::posting::reversalOf(live_.ledger, PostingId(1), at(kJan1st2026 + 41 * kDay), "Undo the sale"),
         metadata("refund-1", 1));
    change(detail::encodeComputedDefinition(ComputedAccountName("Net"), "#4000 - #5000"),
           [&] { live_.computed.define(ComputedAccountName("Net"), "#4000 - #5000"); });
    change(detail::encodeComputedDefinition(ComputedAccountName("Tax"), "@Net * 0.3"),
           [&] { live_.computed.define(ComputedAccountName("Tax"), "@Net * 0.3"); });

    // The replayed key and reversal are enforced, not just recorded.
    EXPECT_THROW(replayed_.apply(encodeEntry(entry(42, "Again", {{"1011", 1}, {"4000", -1}}), live_.chart,
                                             metadata("order-1", std::nullopt))),
                 ledgercore::posting::IdempotencyKeyReusedException);
    EXPECT_THROW(replayed_.apply(encodeEntry(ledgercore::posting::reversalOf(live_.ledger, PostingId(1),
                                                                             at(kJan1st2026 + 42 * kDay), "Twice"),
                                             live_.chart, metadata(std::nullopt, 1))),
                 ledgercore::posting::PostingAlreadyReversedException);
    // The replayed closed period is enforced, not just recorded.
    EXPECT_ANY_THROW(replayed_.apply(encodeEntry(entry(5, "Too late", {{"1011", 1}, {"4000", -1}}),
                                                                live_.chart)));
}

// ---------------------------------------------------------------------
// Rejected records change nothing
// ---------------------------------------------------------------------

class ChangeRecordRejectTest : public ::testing::Test {
protected:
    ChangeRecordRejectTest() {
        s_.apply("ACCOUNT ROOT 1000 Asset \"Cash\"\n");
        s_.apply("ACCOUNT ROOT 4000 Revenue \"Sales\"\n");
        s_.apply("DEFINE-PERIOD 1767225600000000000 1769904000000000000\n");
    }

    // Requires record to be rejected with exactly the given exception
    // type, leaving the session saving exactly as before.
    template <typename Exception>
    void expectRejected(const std::string& record) {
        const std::string before = s_.snapshot();
        const std::uint64_t chartRevision = s_.chart.revision();
        const std::uint64_t ledgerRevision = s_.ledger.revision();
        EXPECT_THROW(s_.apply(record), Exception) << record;
        EXPECT_EQ(s_.snapshot(), before) << record;
        EXPECT_EQ(s_.chart.revision(), chartRevision) << record;
        EXPECT_EQ(s_.ledger.revision(), ledgerRevision) << record;
    }

    Session s_;
};

TEST_F(ChangeRecordRejectTest, AnythingButOneWellFormedChangeIsRejected) {
    expectRejected<PersistenceFormatException>("");
    expectRejected<PersistenceFormatException>("\n");
    expectRejected<PersistenceFormatException>("   \n");
    expectRejected<PersistenceFormatException>("BOGUS 1\n");
    // Records only a snapshot has.
    expectRejected<PersistenceFormatException>("LEDGERCORE-SNAPSHOT v3\n");
    expectRejected<PersistenceFormatException>("CURRENCY USD\n");
    expectRejected<PersistenceFormatException>("PERIOD 1767225600000000000 1769904000000000000 CLOSED\n");
    // Malformed fields.
    expectRejected<PersistenceFormatException>("ACCOUNT ROOT 1100 Asset\n");
    expectRejected<PersistenceFormatException>("ACCOUNT ROOT 1100 Asset \"Bank\n");
    expectRejected<PersistenceFormatException>("DEFINE-PERIOD 1767225600000000000\n");
    expectRejected<PersistenceFormatException>("DEFINE-PERIOD 1 2 3\n");
    expectRejected<PersistenceFormatException>("CLOSE-PERIOD x 1769904000000000000\n");
    expectRejected<PersistenceFormatException>("DEFINE-PERIOD -2208988801000000000 1767225600000000000\n");  // < 1900
    expectRejected<PersistenceFormatException>("ACCOUNT CHILD 9999 9100 \"Orphan\"\n");  // no such parent
    // Codes and names a snapshot could not hold.
    expectRejected<PersistenceFormatException>("ACCOUNT ROOT 1\"1 Asset \"Quote in code\"\n");
    expectRejected<PersistenceFormatException>("ACCOUNT ROOT \"10 00\" Asset \"Space in code\"\n");
    expectRejected<PersistenceFormatException>("ACCOUNT CHILD 1000 \"10 10\" \"Space in child code\"\n");
    expectRejected<PersistenceFormatException>("COMPUTED \"a b\" \"1\"\n");
    // Posting metadata: only KEY <key> then REVERSES <id>, each once. (As
    // for every field, a quoted token whose text needs no quotes, such as
    // KEY "a", reads as the unquoted one; save() never writes it.)
    const std::string lines = "\n  DEBIT 1000 100\n  CREDIT 4000 100\n";
    const std::string head = "ENTRY 1767312000000000000 \"Sale\"";
    for (const std::string& tail : std::vector<std::string>{" KEY", " KEY a b", " REVERSES", " REVERSES 1 KEY a", " KEY a KEY b",
                                    " REVERSES 1 REVERSES 1", " NOTE x", " REVERSES 0", " REVERSES -1",
                                    " REVERSES x", " KEY \"a b\""}) {
        expectRejected<PersistenceFormatException>(head + tail + lines);
    }
    // A key outside IdempotencyKey's alphabet is unquoted yet invalid.
    expectRejected<ledgercore::ledger::InvalidIdempotencyKeyException>(head + " KEY a/b" + lines);
}

TEST_F(ChangeRecordRejectTest, AnythingAfterTheChangeIsRejectedBeforeTheChangeIsMade) {
    expectRejected<PersistenceFormatException>("ACCOUNT ROOT 1100 Asset \"Bank\"\nACCOUNT ROOT 1200 Asset \"Safe\"\n");
    expectRejected<PersistenceFormatException>("ACCOUNT ROOT 1100 Asset \"Bank\"\n  DEBIT 1000 1\n");
    expectRejected<PersistenceFormatException>("DEFINE-PERIOD 1769904000000000000 1772323200000000000\n\n");
    const std::string sale = "ENTRY 1767312000000000000 \"Sale\"\n  DEBIT 1000 100\n  CREDIT 4000 100\n";
    expectRejected<PersistenceFormatException>(sale + "\n");
    expectRejected<PersistenceFormatException>(sale + "ACCOUNT ROOT 1100 Asset \"Bank\"\n");
    expectRejected<PersistenceFormatException>(sale + "  NOTE x\n");
    // ...while the same entry on its own is accepted.
    EXPECT_NO_THROW(s_.apply(sale));
}

TEST_F(ChangeRecordRejectTest, AChangeTheStateRefusesIsRejected) {
    expectRejected<ledgercore::LedgerException>("ACCOUNT ROOT 1000 Asset \"Duplicate\"\n");
    expectRejected<ledgercore::LedgerException>("CLOSE-PERIOD 1769904000000000000 1772323200000000000\n");
    expectRejected<ledgercore::LedgerException>("ENTRY 1767312000000000000 \"Unbalanced\"\n  DEBIT 1000 100\n  CREDIT 4000 99\n");
    expectRejected<ledgercore::LedgerException>("COMPUTED Bad \"#4000 +\"\n");
    // A reversal of a posting that does not exist.
    expectRejected<ledgercore::posting::UnknownPostingException>(
        "ENTRY 1767312000000000000 \"Undo\" REVERSES 1\n  CREDIT 1000 100\n  DEBIT 4000 100\n");
}

// ---------------------------------------------------------------------
// Unrepresentable changes are refused when encoded
// ---------------------------------------------------------------------

TEST(ChangeRecordTest, AChangeTheFormatCannotRepresentIsRefusedWhenEncoded) {
    Session s;
    s.chart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset);
    s.chart.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue);
    const auto lines = std::vector<JournalEntryLine>{JournalEntryLine::debit(s.account("1000").id(), usd(1)),
                                                     JournalEntryLine::credit(s.account("4000").id(), usd(1))};

    constexpr std::int64_t kYear1850 = -3786825600;
    // After the format's range, but before 2262: system_clock counts int64
    // nanoseconds on Linux, so a later date is not representable at all.
    constexpr std::int64_t kYear2250 = 8835955200;
    EXPECT_THROW(encodeEntry(JournalEntry::create(at(kYear1850), "Old", lines), s.chart),
                 PersistenceException);
    EXPECT_THROW(encodeEntry(JournalEntry::create(at(kYear2250), "Far", lines), s.chart),
                 PersistenceException);
    EXPECT_THROW(detail::encodeDefinePeriod(Period(at(kYear1850), at(kJan1st2026))), PersistenceException);
    EXPECT_THROW(detail::encodeClosePeriod(Period(at(kJan1st2026), at(kYear2250))), PersistenceException);
    EXPECT_THROW(detail::encodeRootAccount(AccountCode("10 00"), "Spaced", AccountType::Asset), PersistenceException);
    EXPECT_THROW(detail::encodeChildAccount(AccountCode("1000"), AccountCode("1\"1"), "Quoted"), PersistenceException);
}

} // namespace
