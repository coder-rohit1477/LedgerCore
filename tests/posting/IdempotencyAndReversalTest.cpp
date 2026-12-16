// Posting requests beyond their entry (ledger::PostingMetadata):
//   - an idempotency key makes a retried request post at most once:
//     submit() replays the same request, refuses a different one under the
//     same key, and a request that fails does not use its key up;
//   - a reversal is the exact mirror of a posting that is neither closing
//     nor a reversal, not reversed already, and dated no earlier -- the
//     only way to undo a posted entry, which is never edited.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountId.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/ChartOfAccounts.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/Ledger.h"
#include "ledgercore/ledger/LedgerExceptions.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"

namespace {

using ledgercore::domain::AccountCode;
using ledgercore::domain::AccountId;
using ledgercore::domain::AccountType;
using ledgercore::domain::ChartOfAccounts;
using ledgercore::domain::Currency;
using ledgercore::domain::JournalEntry;
using ledgercore::domain::JournalEntryLine;
using ledgercore::domain::Money;
using ledgercore::domain::Period;
using ledgercore::ledger::IdempotencyKey;
using ledgercore::ledger::InvalidIdempotencyKeyException;
using ledgercore::ledger::Ledger;
using ledgercore::ledger::PostingId;
using ledgercore::ledger::PostingMetadata;
using ledgercore::posting::AccountNotFoundException;
using ledgercore::posting::ClosedPeriodPostingException;
using ledgercore::posting::findReplay;
using ledgercore::posting::IdempotencyKeyReusedException;
using ledgercore::posting::InvalidReversalException;
using ledgercore::posting::post;
using ledgercore::posting::PostingAlreadyReversedException;
using ledgercore::posting::PostingOutcome;
using ledgercore::posting::prepare;
using ledgercore::posting::reversalOf;
using ledgercore::posting::submit;
using ledgercore::posting::UnknownPostingException;

std::chrono::system_clock::time_point day(int n) {
    return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * n);
}

Money usd(std::int64_t major) {
    return Money::fromMajorUnits(major, 0, Currency("USD"));
}

PostingMetadata keyed(const std::string& key) {
    PostingMetadata metadata;
    metadata.idempotencyKey = IdempotencyKey(key);
    return metadata;
}

PostingMetadata reversing(PostingId original, std::optional<std::string> key = std::nullopt) {
    PostingMetadata metadata;
    metadata.reverses = original;
    if (key.has_value()) {
        metadata.idempotencyKey = IdempotencyKey(*key);
    }
    return metadata;
}

// Cash, Receivable, Sales, Retained Earnings, and one sale (posting #1):
// Cash 100 / Sales 100, on day 10.
struct Books {
    ChartOfAccounts chart;
    Ledger ledger{Currency("USD")};
    AccountId cash{0};
    AccountId receivable{0};
    AccountId sales{0};
    AccountId retained{0};
    PostingId sale{0};

    Books() {
        cash = chart.addRootAccount(AccountCode("1000"), "Cash", AccountType::Asset).id();
        receivable = chart.addRootAccount(AccountCode("1100"), "Receivable", AccountType::Asset).id();
        retained = chart.addRootAccount(AccountCode("3100"), "Retained", AccountType::Equity).id();
        sales = chart.addRootAccount(AccountCode("4000"), "Sales", AccountType::Revenue).id();
        sale = post(saleEntry(day(10), "Sale", 100), chart, ledger);
    }

    JournalEntry saleEntry(std::chrono::system_clock::time_point date, const std::string& description,
                           std::int64_t amount) const {
        return JournalEntry::create(date, description,
                                    {JournalEntryLine::debit(cash, usd(amount)), JournalEntryLine::credit(sales, usd(amount))});
    }
};

// ---------------------------------------------------------------------
// Idempotency keys
// ---------------------------------------------------------------------

TEST(IdempotencyKeyTest, AcceptsTheDocumentedAlphabetUpToTheMaximumLength) {
    EXPECT_EQ(IdempotencyKey("order-42_v2.1:retry").value(), "order-42_v2.1:retry");
    EXPECT_EQ(IdempotencyKey("3f2504e0-4f89-11d3-9a0c-0305e82c3301").value(), "3f2504e0-4f89-11d3-9a0c-0305e82c3301");
    EXPECT_NO_THROW(IdempotencyKey(std::string(IdempotencyKey::kMaxLength, 'k')));
}

TEST(IdempotencyKeyTest, RejectsEmptyOverlongAndUnsafeKeys) {
    EXPECT_THROW(IdempotencyKey(""), InvalidIdempotencyKeyException);
    EXPECT_THROW(IdempotencyKey(std::string(IdempotencyKey::kMaxLength + 1, 'k')), InvalidIdempotencyKeyException);
    // Each would need quoting or escaping somewhere a key is written.
    const std::vector<std::string> unsafe = {"a b", "a\"b", "a\\b", "a\nb", "a/b", "a#b", "caf\xC3\xA9",
                                             std::string("a\0b", 3)};
    for (const std::string& bad : unsafe) {
        EXPECT_THROW(IdempotencyKey{bad}, InvalidIdempotencyKeyException) << bad;
    }
}

TEST(IdempotencyTest, APostingRecordsItsKey) {
    Books books;
    const PostingId id = post(books.saleEntry(day(11), "Sale", 5), keyed("order-1"), books.chart, books.ledger);

    const auto* posted = books.ledger.findByIdempotencyKey(IdempotencyKey("order-1"));
    ASSERT_NE(posted, nullptr);
    EXPECT_EQ(posted->id(), id);
    EXPECT_EQ(posted->idempotencyKey(), IdempotencyKey("order-1"));
    EXPECT_FALSE(posted->reverses().has_value());
    EXPECT_EQ(books.ledger.findByIdempotencyKey(IdempotencyKey("order-2")), nullptr);
    // An unkeyed posting has no key.
    EXPECT_FALSE(books.ledger.findPosting(books.sale)->idempotencyKey().has_value());
}

TEST(IdempotencyTest, RetryingTheSameRequestReplaysItAndChangesNothing) {
    Books books;
    const JournalEntry entry = books.saleEntry(day(11), "Sale", 5);
    const PostingOutcome first = submit(entry, keyed("order-1"), books.chart, books.ledger);
    ASSERT_FALSE(first.replayed);
    const std::uint64_t revision = books.ledger.revision();

    for (int retry = 0; retry < 3; ++retry) {
        const PostingOutcome again = submit(entry, keyed("order-1"), books.chart, books.ledger);
        EXPECT_TRUE(again.replayed);
        EXPECT_EQ(again.id, first.id);
    }
    EXPECT_EQ(books.ledger.revision(), revision);
    EXPECT_EQ(books.ledger.postedEntries().size(), 2u);
    EXPECT_EQ(books.ledger.balance(books.cash), usd(105));
}

TEST(IdempotencyTest, TheSameKeyWithADifferentRequestIsRefused) {
    Books books;
    submit(books.saleEntry(day(11), "Sale", 5), keyed("order-1"), books.chart, books.ledger);
    const std::uint64_t revision = books.ledger.revision();

    const std::vector<JournalEntry> different = {
        books.saleEntry(day(11), "Sale", 6),       // amount
        books.saleEntry(day(12), "Sale", 5),       // date
        books.saleEntry(day(11), "Sale #2", 5),    // description
        JournalEntry::create(day(11), "Sale",      // lines in another order
                             {JournalEntryLine::credit(books.sales, usd(5)), JournalEntryLine::debit(books.cash, usd(5))}),
        JournalEntry::create(day(11), "Sale",      // account
                             {JournalEntryLine::debit(books.receivable, usd(5)),
                              JournalEntryLine::credit(books.sales, usd(5))}),
    };
    for (const JournalEntry& entry : different) {
        EXPECT_THROW(submit(entry, keyed("order-1"), books.chart, books.ledger), IdempotencyKeyReusedException);
        EXPECT_THROW(findReplay(entry, keyed("order-1"), books.ledger), IdempotencyKeyReusedException);
    }
    // Same entry, but now claiming to reverse something.
    EXPECT_THROW(submit(books.saleEntry(day(11), "Sale", 5), reversing(books.sale, "order-1"), books.chart, books.ledger),
                 IdempotencyKeyReusedException);
    EXPECT_EQ(books.ledger.revision(), revision);
}

TEST(IdempotencyTest, TheConflictMessageNamesTheKeyAndTheEarlierPosting) {
    Books books;
    submit(books.saleEntry(day(11), "Sale", 5), keyed("order-1"), books.chart, books.ledger);
    try {
        submit(books.saleEntry(day(11), "Sale", 6), keyed("order-1"), books.chart, books.ledger);
        FAIL() << "expected IdempotencyKeyReusedException";
    } catch (const IdempotencyKeyReusedException& e) {
        EXPECT_STREQ(e.what(), "Idempotency key 'order-1' was already used by posting #2 for a different request");
    }
}

TEST(IdempotencyTest, PrepareAndPostRefuseAUsedKeyEvenForTheSameRequest) {
    // The strict path, used when replaying a snapshot: a key twice is an
    // error there, never a retry.
    Books books;
    const JournalEntry entry = books.saleEntry(day(11), "Sale", 5);
    post(entry, keyed("order-1"), books.chart, books.ledger);
    const std::uint64_t revision = books.ledger.revision();

    EXPECT_THROW(prepare(entry, keyed("order-1"), books.chart, books.ledger), IdempotencyKeyReusedException);
    EXPECT_THROW(post(entry, keyed("order-1"), books.chart, books.ledger), IdempotencyKeyReusedException);
    EXPECT_EQ(books.ledger.revision(), revision);
}

TEST(IdempotencyTest, ARetryReplaysEvenIfTheRequestWouldNowBeRejected) {
    // The client is asking "did my request happen?" -- the answer must not
    // change because the ledger did: here the entry's period has closed.
    Books books;
    const JournalEntry entry = books.saleEntry(day(11), "Sale", 5);
    const PostingOutcome first = submit(entry, keyed("order-1"), books.chart, books.ledger);
    const Period period(day(0), day(30));
    books.ledger.defineAccountingPeriod(period);
    books.ledger.closeAccountingPeriod(period);
    ASSERT_THROW(post(books.saleEntry(day(11), "Sale", 5), books.chart, books.ledger), ClosedPeriodPostingException);

    const PostingOutcome again = submit(entry, keyed("order-1"), books.chart, books.ledger);
    EXPECT_TRUE(again.replayed);
    EXPECT_EQ(again.id, first.id);
}

TEST(IdempotencyTest, ARejectedRequestDoesNotUseItsKeyUp) {
    Books books;
    const JournalEntry bad = JournalEntry::create(
        day(11), "Sale", {JournalEntryLine::debit(AccountId(999), usd(5)), JournalEntryLine::credit(books.sales, usd(5))});
    EXPECT_THROW(submit(bad, keyed("order-1"), books.chart, books.ledger), AccountNotFoundException);
    EXPECT_EQ(books.ledger.findByIdempotencyKey(IdempotencyKey("order-1")), nullptr);

    const PostingOutcome fixed = submit(books.saleEntry(day(11), "Sale", 5), keyed("order-1"), books.chart, books.ledger);
    EXPECT_FALSE(fixed.replayed);
    EXPECT_EQ(books.ledger.postedEntries().size(), 2u);
}

TEST(IdempotencyTest, RequestsWithoutAKeyAlwaysPost) {
    Books books;
    const JournalEntry entry = books.saleEntry(day(11), "Sale", 5);
    EXPECT_FALSE(findReplay(entry, PostingMetadata{}, books.ledger).has_value());
    EXPECT_FALSE(submit(entry, PostingMetadata{}, books.chart, books.ledger).replayed);
    EXPECT_FALSE(submit(entry, PostingMetadata{}, books.chart, books.ledger).replayed);
    EXPECT_EQ(books.ledger.postedEntries().size(), 3u);
}

// ---------------------------------------------------------------------
// Reversals
// ---------------------------------------------------------------------

TEST(ReversalTest, AReversalMirrorsItsOriginalAndNetsItToZero) {
    Books books;
    const JournalEntry reversal = reversalOf(books.ledger, books.sale, day(12), "Reverse sale: wrong customer");
    ASSERT_EQ(reversal.lines().size(), 2u);
    EXPECT_EQ(reversal.lines()[0], JournalEntryLine::credit(books.cash, usd(100)));
    EXPECT_EQ(reversal.lines()[1], JournalEntryLine::debit(books.sales, usd(100)));
    EXPECT_EQ(reversal.date(), day(12));
    EXPECT_FALSE(reversal.isClosing());

    const PostingId id = post(reversal, reversing(books.sale), books.chart, books.ledger);

    EXPECT_EQ(books.ledger.balance(books.cash), usd(0));
    EXPECT_EQ(books.ledger.balance(books.sales), usd(0));
    EXPECT_EQ(books.ledger.findPosting(id)->reverses(), books.sale);
    EXPECT_EQ(books.ledger.reversalOf(books.sale), id);
    EXPECT_FALSE(books.ledger.reversalOf(id).has_value());
    // The original is untouched: posted entries are never edited.
    EXPECT_EQ(books.ledger.findPosting(books.sale)->entry(), books.saleEntry(day(10), "Sale", 100));
}

TEST(ReversalTest, FindPostingLooksUpByPostingId) {
    Books books;
    const PostingId second = post(books.saleEntry(day(11), "Second", 5), books.chart, books.ledger);
    EXPECT_EQ(books.ledger.findPosting(books.sale)->entry().description(), "Sale");
    EXPECT_EQ(books.ledger.findPosting(second)->entry().description(), "Second");
    EXPECT_EQ(books.ledger.findPosting(PostingId(0)), nullptr);
    EXPECT_EQ(books.ledger.findPosting(PostingId(3)), nullptr);
}

TEST(ReversalTest, APostingThatDoesNotExistCannotBeReversed) {
    Books books;
    EXPECT_THROW(reversalOf(books.ledger, PostingId(2), day(12), "Reverse"), UnknownPostingException);
    const JournalEntry mirror = reversalOf(books.ledger, books.sale, day(12), "Reverse");
    for (const PostingId missing : {PostingId(0), PostingId(2), PostingId(UINT64_MAX)}) {
        EXPECT_THROW(prepare(mirror, reversing(missing), books.chart, books.ledger), UnknownPostingException);
    }
}

TEST(ReversalTest, APostingIsReversedAtMostOnce) {
    Books books;
    const JournalEntry mirror = reversalOf(books.ledger, books.sale, day(12), "Reverse");
    const PostingId first = post(mirror, reversing(books.sale), books.chart, books.ledger);
    const std::uint64_t revision = books.ledger.revision();

    try {
        post(mirror, reversing(books.sale), books.chart, books.ledger);
        FAIL() << "expected PostingAlreadyReversedException";
    } catch (const PostingAlreadyReversedException& e) {
        EXPECT_STREQ(e.what(), "Cannot reverse posting #1: posting #2 already reversed it");
    }
    EXPECT_EQ(first, PostingId(2));
    EXPECT_EQ(books.ledger.revision(), revision);
}

TEST(ReversalTest, AReversalCannotItselfBeReversed) {
    // Undoing a correction is a new correcting entry, not a reversal chain.
    Books books;
    const PostingId reversal =
        post(reversalOf(books.ledger, books.sale, day(12), "Reverse"), reversing(books.sale), books.chart, books.ledger);
    EXPECT_THROW(post(reversalOf(books.ledger, reversal, day(13), "Undo"), reversing(reversal), books.chart, books.ledger),
                 InvalidReversalException);
}

TEST(ReversalTest, AClosingEntryCannotBeReversed) {
    Books books;
    const PostingId closing = post(JournalEntry::createClosing(day(20), "Close", {JournalEntryLine::debit(books.sales, usd(100)),
                                                                                  JournalEntryLine::credit(books.retained, usd(100))}),
                                   books.chart, books.ledger);
    EXPECT_THROW(post(reversalOf(books.ledger, closing, day(21), "Reopen"), reversing(closing), books.chart, books.ledger),
                 InvalidReversalException);
}

TEST(ReversalTest, AReversalMustBeTheExactMirror) {
    Books books;
    const std::vector<JournalEntry> notMirrors = {
        // the original itself, unmirrored
        books.saleEntry(day(12), "Reverse", 100),
        // a partial amount
        JournalEntry::create(day(12), "Reverse",
                             {JournalEntryLine::credit(books.cash, usd(40)), JournalEntryLine::debit(books.sales, usd(40))}),
        // mirrored, but lines in another order
        JournalEntry::create(day(12), "Reverse",
                             {JournalEntryLine::debit(books.sales, usd(100)), JournalEntryLine::credit(books.cash, usd(100))}),
        // another account
        JournalEntry::create(day(12), "Reverse", {JournalEntryLine::credit(books.receivable, usd(100)),
                                                  JournalEntryLine::debit(books.sales, usd(100))}),
        // an extra pair of lines
        JournalEntry::create(day(12), "Reverse",
                             {JournalEntryLine::credit(books.cash, usd(100)), JournalEntryLine::debit(books.sales, usd(100)),
                              JournalEntryLine::debit(books.cash, usd(1)), JournalEntryLine::credit(books.receivable, usd(1))}),
    };
    for (const JournalEntry& entry : notMirrors) {
        EXPECT_THROW(prepare(entry, reversing(books.sale), books.chart, books.ledger), InvalidReversalException)
            << entry.description();
    }
    EXPECT_FALSE(books.ledger.reversalOf(books.sale).has_value());
}

TEST(ReversalTest, AReversalCannotPredateItsOriginal) {
    Books books;
    EXPECT_THROW(post(reversalOf(books.ledger, books.sale, day(9), "Reverse"), reversing(books.sale), books.chart, books.ledger),
                 InvalidReversalException);
    // The same day is fine.
    EXPECT_NO_THROW(
        post(reversalOf(books.ledger, books.sale, day(10), "Reverse"), reversing(books.sale), books.chart, books.ledger));
}

TEST(ReversalTest, AnEntryInAClosedPeriodIsCorrectedByAReversalInAnOpenOne) {
    // The reason reversals exist: a closed period cannot be edited, so the
    // correction lands in the current period.
    Books books;
    const Period january(day(0), day(31));
    books.ledger.defineAccountingPeriod(january);
    books.ledger.closeAccountingPeriod(january);

    EXPECT_THROW(post(reversalOf(books.ledger, books.sale, day(20), "Reverse"), reversing(books.sale), books.chart,
                      books.ledger),
                 ClosedPeriodPostingException);
    const PostingId reversal =
        post(reversalOf(books.ledger, books.sale, day(40), "Reverse"), reversing(books.sale), books.chart, books.ledger);
    EXPECT_EQ(books.ledger.reversalOf(books.sale), reversal);
    EXPECT_EQ(books.ledger.balance(books.cash), usd(0));
}

TEST(ReversalTest, AReversalCanCarryAnIdempotencyKey) {
    Books books;
    const JournalEntry mirror = reversalOf(books.ledger, books.sale, day(12), "Reverse");
    const PostingOutcome first = submit(mirror, reversing(books.sale, "refund-7"), books.chart, books.ledger);
    // Retrying is a replay, not "already reversed".
    const PostingOutcome again = submit(mirror, reversing(books.sale, "refund-7"), books.chart, books.ledger);
    EXPECT_TRUE(again.replayed);
    EXPECT_EQ(again.id, first.id);
    EXPECT_EQ(books.ledger.postedEntries().size(), 2u);
}

} // namespace
