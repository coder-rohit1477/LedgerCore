#include "ledgercore/persistence/SessionStore.h"

#include <cctype>
#include <charconv>
#include <chrono>
#include <fstream>
#include <memory>
#include <ostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/DateFormatting.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/domain/Period.h"
#include "ledgercore/formula/ComputedAccountName.h"
#include "ledgercore/ledger/AccountingPeriod.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/PostedJournalEntry.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"

#include "ChangeRecord.h"
#include "DurableFile.h"
#include "SnapshotStream.h"
#include "TimestampConversion.h"

namespace ledgercore::persistence {

namespace {

// v1: ACCOUNT, ENTRY, COMPUTED records.
// v2: v1 plus CLOSING records (JournalEntryKind::Closing entries, same
//     layout as ENTRY). save() writes v2 only when the ledger actually
//     contains a closing entry, so every snapshot without one stays
//     byte-identical v1 and readable by v1-only builds; a v1-only build
//     rejects a v2 file by version rather than misreading CLOSING.
//
// v3: v2 plus PERIOD records (Ledger accounting periods). Written only when
//     the ledger defines at least one accounting period, so snapshots
//     without periods keep their v1/v2 bytes.
//
// v4: v3 plus posting metadata -- an ENTRY or CLOSING record may end with
//     KEY <idempotency key> and then REVERSES <posting id>, in that order,
//     each at most once. Written only when some posting has either, so
//     every other snapshot keeps its v1-v3 bytes. A posting id is the
//     posting's 1-based position in the journal, which replaying the
//     journal in order reproduces.
constexpr int kFormatVersionV1 = 1;
constexpr int kFormatVersionWithClosing = 2;
constexpr int kFormatVersionWithPeriods = 3;
constexpr int kFormatVersionWithMetadata = 4;
constexpr int kFormatVersionWithRecordedTime = 5;
constexpr int kLatestFormatVersion = kFormatVersionWithRecordedTime;
constexpr char kHeaderPrefix[] = "LEDGERCORE-SNAPSHOT v";

// ---------------------------------------------------------------------
// Text encoding: escaping, tokenizing, account-type tokens, integers
// ---------------------------------------------------------------------

// Wraps text in a double-quoted, backslash-escaped field: '"' -> \", '\'
// -> \\, and an embedded newline -> \n (two characters), so a name,
// description, or formula source containing any of those still occupies
// exactly one line and round-trips exactly through readQuoted() below.
std::string escapeQuoted(const std::string& text) {
    std::string result;
    result.reserve(text.size() + 2);
    result.push_back('"');
    for (const char c : text) {
        switch (c) {
            case '"':
                result += "\\\"";
                break;
            case '\\':
                result += "\\\\";
                break;
            case '\n':
                result += "\\n";
                break;
            default:
                result.push_back(c);
        }
    }
    result.push_back('"');
    return result;
}

// An unquoted field (an AccountCode or a ComputedAccountName) has no
// escaping of its own -- the grammar relies on whitespace to separate
// fields -- so any value that could not survive that must be rejected at
// save time rather than silently producing an unparseable file.
bool isSafeUnquotedField(const std::string& text) {
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0 || c == '"') {
            return false;
        }
    }
    return true;
}

std::string accountTypeToToken(domain::AccountType type) {
    switch (type) {
        case domain::AccountType::Asset:
            return "Asset";
        case domain::AccountType::Liability:
            return "Liability";
        case domain::AccountType::Equity:
            return "Equity";
        case domain::AccountType::Revenue:
            return "Revenue";
        case domain::AccountType::Expense:
            return "Expense";
    }
    throw PersistenceException("internal: unrecognized AccountType while saving");
}

domain::AccountType tokenToAccountType(const std::string& token, std::size_t lineNumber) {
    if (token == "Asset") {
        return domain::AccountType::Asset;
    }
    if (token == "Liability") {
        return domain::AccountType::Liability;
    }
    if (token == "Equity") {
        return domain::AccountType::Equity;
    }
    if (token == "Revenue") {
        return domain::AccountType::Revenue;
    }
    if (token == "Expense") {
        return domain::AccountType::Expense;
    }
    throw PersistenceFormatException("unknown AccountType token '" + token + "' at line "
                                      + std::to_string(lineNumber));
}

std::int64_t parseInt64Field(const std::string& text, const std::string& context, std::size_t lineNumber) {
    std::int64_t value = 0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const std::from_chars_result result = std::from_chars(begin, end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        throw PersistenceFormatException("malformed integer for " + context + " ('" + text + "') at line "
                                          + std::to_string(lineNumber));
    }
    return value;
}

// Splits one record line into whitespace-separated tokens, treating a
// double-quoted, backslash-escaped run (see escapeQuoted()) as a single
// token wherever it appears. Throws PersistenceFormatException for an
// unterminated quote or an unrecognized escape sequence -- both are
// structural corruption, not something a caller could recover from.
std::vector<std::string> tokenizeRecordLine(const std::string& line, std::size_t lineNumber) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    const std::size_t n = line.size();

    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(line[i])) != 0) {
            ++i;
        }
        if (i >= n) {
            break;
        }

        if (line[i] == '"') {
            ++i;
            std::string value;
            bool closed = false;
            while (i < n) {
                const char c = line[i];
                if (c == '"') {
                    closed = true;
                    ++i;
                    break;
                }
                if (c == '\\') {
                    if (i + 1 >= n) {
                        throw PersistenceFormatException("unterminated escape sequence at line "
                                                           + std::to_string(lineNumber));
                    }
                    const char next = line[i + 1];
                    if (next == '"') {
                        value.push_back('"');
                    } else if (next == '\\') {
                        value.push_back('\\');
                    } else if (next == 'n') {
                        value.push_back('\n');
                    } else {
                        throw PersistenceFormatException(std::string("unsupported escape sequence '\\") + next
                                                           + "' at line " + std::to_string(lineNumber));
                    }
                    i += 2;
                    continue;
                }
                value.push_back(c);
                ++i;
            }
            if (!closed) {
                throw PersistenceFormatException("unterminated quoted field at line " + std::to_string(lineNumber));
            }
            tokens.push_back(std::move(value));
        } else {
            const std::size_t start = i;
            while (i < n && std::isspace(static_cast<unsigned char>(line[i])) == 0) {
                ++i;
            }
            tokens.push_back(line.substr(start, i - start));
        }
    }
    return tokens;
}

bool isBlank(const std::string& line) {
    for (const char c : line) {
        if (std::isspace(static_cast<unsigned char>(c)) == 0) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------
// Date encoding: full-precision, deterministic, not locale-dependent
// ---------------------------------------------------------------------

// The supported date range (see SessionStore.h) in the file's own unit.
// Both products are compile-time constants well inside std::int64_t, so
// computing them cannot overflow (a constexpr overflow would not compile).
constexpr std::int64_t kNanosPerSecond = 1'000'000'000;
constexpr std::int64_t kMinSupportedNanos = kMinSupportedDateEpochSeconds * kNanosPerSecond;
constexpr std::int64_t kEndOfSupportedNanos = kEndOfSupportedDatesEpochSeconds * kNanosPerSecond;

std::chrono::system_clock::time_point timePointFromEpochSeconds(std::int64_t seconds) {
    return std::chrono::system_clock::time_point{}
           + std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(seconds));
}

// Compares time_points in system_clock's own duration -- no unit
// conversion of the (possibly far out-of-range) date itself -- so this is
// safe for every representable time_point.
bool isSupportedDate(std::chrono::system_clock::time_point tp) {
    return tp >= timePointFromEpochSeconds(kMinSupportedDateEpochSeconds)
           && tp < timePointFromEpochSeconds(kEndOfSupportedDatesEpochSeconds);
}

// A period may end exactly at the end of the supported range (its end is
// exclusive), so its bounds are checked as [min, end] rather than with
// isSupportedDate(); either way both convert to nanoseconds safely.
bool isSupportedPeriod(const domain::Period& period) {
    return period.start() >= timePointFromEpochSeconds(kMinSupportedDateEpochSeconds)
           && period.end() <= timePointFromEpochSeconds(kEndOfSupportedDatesEpochSeconds);
}

// Precondition: isSupportedDate(tp), which guarantees the conversion to
// nanoseconds below cannot overflow.
std::int64_t nanosSinceEpoch(std::chrono::system_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

// Rebuilds a persisted instant exactly, or rejects it: a timestamp finer
// than this platform's system_clock tick (written where the clock is
// finer) is never rounded, since rounding can move an entry or period
// bound across a day, period, or as-of boundary.
//
// Precondition: kMinSupportedNanos <= nanos <= kEndOfSupportedNanos.
std::chrono::system_clock::time_point timePointFromNanos(std::int64_t nanos, const std::string& field,
                                                         std::size_t lineNumber) {
    const std::optional<std::chrono::system_clock::duration> sinceEpoch =
        detail::exactDurationFromNanos<std::chrono::system_clock::duration>(nanos);
    if (!sinceEpoch) {
        throw PersistenceFormatException(field + " " + std::to_string(nanos) + " at line " + std::to_string(lineNumber)
                                          + " cannot be represented exactly by this platform's clock");
    }
    return std::chrono::system_clock::time_point{} + *sinceEpoch;
}

// ---------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------

void ensureRepresentableCode(const domain::AccountCode& code) {
    if (!isSafeUnquotedField(code.value())) {
        throw PersistenceException("AccountCode '" + code.value()
                                    + "' cannot be represented in this file format (contains whitespace or '\"')");
    }
}

void writeAccount(std::ostream& out, const domain::Account& account) {
    const domain::Account* parent = account.parent();
    out << (parent == nullptr ? detail::encodeRootAccount(account.code(), account.name(), account.type())
                              : detail::encodeChildAccount(parent->code(), account.code(), account.name()));
}

std::string encodePeriodBounds(const domain::Period& period) {
    if (!isSupportedPeriod(period)) {
        throw PersistenceException("Accounting period [" + domain::formatUtc(period.start()) + ", "
                                   + domain::formatUtc(period.end())
                                   + ") is outside the supported date range "
                                     "[1900-01-01T00:00:00Z, 2200-01-01T00:00:00Z]");
    }
    return std::to_string(nanosSinceEpoch(period.start())) + ' ' + std::to_string(nanosSinceEpoch(period.end()));
}

} // namespace

namespace detail {

std::string encodeRootAccount(const domain::AccountCode& code, const std::string& name, domain::AccountType type) {
    ensureRepresentableCode(code);
    return "ACCOUNT ROOT " + code.value() + ' ' + accountTypeToToken(type) + ' ' + escapeQuoted(name) + '\n';
}

std::string encodeChildAccount(const domain::AccountCode& parentCode, const domain::AccountCode& code,
                               const std::string& name) {
    ensureRepresentableCode(parentCode);
    ensureRepresentableCode(code);
    return "ACCOUNT CHILD " + parentCode.value() + ' ' + code.value() + ' ' + escapeQuoted(name) + '\n';
}

std::string encodeJournalEntry(const domain::JournalEntry& entry, const ledger::PostingMetadata& metadata,
                               const domain::ChartOfAccounts& chart) {
    if (!isSupportedDate(entry.date())) {
        throw PersistenceException("JournalEntry \"" + entry.description()
                                    + "\" has a date outside the supported range "
                                      "[1900-01-01T00:00:00Z, 2200-01-01T00:00:00Z)");
    }
    std::string record = (entry.isClosing() ? "CLOSING " : "ENTRY ") + std::to_string(nanosSinceEpoch(entry.date()))
                         + ' ' + escapeQuoted(entry.description());
    // An IdempotencyKey's alphabet never needs quoting (isSafeUnquotedField).
    if (metadata.idempotencyKey.has_value()) {
        record += " KEY " + metadata.idempotencyKey->value();
    }
    if (metadata.reverses.has_value()) {
        record += " REVERSES " + std::to_string(metadata.reverses->value());
    }
    if (const std::optional<std::chrono::system_clock::time_point>& recordedAt = metadata.recordedAt) {
        if (!isSupportedDate(*recordedAt)) {
            throw PersistenceException("JournalEntry \"" + entry.description()
                                        + "\" has a recorded time outside the supported range "
                                          "[1900-01-01T00:00:00Z, 2200-01-01T00:00:00Z)");
        }
        record += " AT " + std::to_string(nanosSinceEpoch(*recordedAt));
    }
    record += '\n';
    for (const domain::JournalEntryLine& line : entry.lines()) {
        const domain::Account* account = chart.findById(line.accountId());
        if (account == nullptr) {
            throw PersistenceException(
                "cannot resolve a posted line's account while saving -- chart does not correspond to ledger");
        }
        if (!isSafeUnquotedField(account->code().value())) {
            throw PersistenceException("AccountCode '" + account->code().value()
                                        + "' cannot be represented in this file format");
        }
        record += (line.isDebit() ? "  DEBIT " : "  CREDIT ") + account->code().value() + ' '
                  + std::to_string(line.amount().minorUnits()) + '\n';
    }
    return record;
}

std::string encodeDefinePeriod(const domain::Period& period) {
    return "DEFINE-PERIOD " + encodePeriodBounds(period) + '\n';
}

std::string encodeClosePeriod(const domain::Period& period) {
    return "CLOSE-PERIOD " + encodePeriodBounds(period) + '\n';
}

std::string encodeComputedDefinition(const formula::ComputedAccountName& name, const std::string& formulaSource) {
    if (!isSafeUnquotedField(name.value())) {
        throw PersistenceException("computed account name '" + name.value()
                                    + "' cannot be represented in this file format");
    }
    return "COMPUTED " + name.value() + ' ' + escapeQuoted(formulaSource) + '\n';
}

} // namespace detail

namespace detail {

void writeSnapshot(std::ostream& out, const domain::ChartOfAccounts& chart, const ledger::Ledger& ledger,
                   const computed::ComputedAccountRegistry& computedAccounts) {
    bool hasClosingEntry = false;
    bool hasMetadata = false;
    bool hasRecordedTime = false;
    for (const ledger::PostedJournalEntry& posted : ledger.postedEntries()) {
        hasClosingEntry = hasClosingEntry || posted.entry().isClosing();
        hasMetadata = hasMetadata || posted.idempotencyKey().has_value() || posted.reverses().has_value();
        hasRecordedTime = hasRecordedTime || posted.recordedAt().has_value();
    }
    const int version = hasRecordedTime                     ? kFormatVersionWithRecordedTime
                        : hasMetadata                       ? kFormatVersionWithMetadata
                        : !ledger.accountingPeriods().empty() ? kFormatVersionWithPeriods
                        : hasClosingEntry                   ? kFormatVersionWithClosing
                                                            : kFormatVersionV1;
    out << kHeaderPrefix << version << '\n';
    out << "CURRENCY " << ledger.currency().code() << '\n';

    // Parent-before-child pre-order, iterative (bounded stack for any depth).
    chart.forEachAccountPreOrder(
        [&out](const domain::Account& account, std::size_t /*depth*/) { writeAccount(out, account); });

    for (const ledger::PostedJournalEntry& posted : ledger.postedEntries()) {
        out << encodeJournalEntry(posted.entry(), posted.metadata(), chart);
    }

    // Written after every journal record, in start order. The position is
    // cosmetic: load() applies periods only after replaying the whole
    // journal, wherever they appear.
    for (const ledger::AccountingPeriod& accountingPeriod : ledger.accountingPeriods()) {
        out << "PERIOD " << encodePeriodBounds(accountingPeriod.period()) << ' '
            << (accountingPeriod.isClosed() ? "CLOSED" : "OPEN") << '\n';
    }

    for (const computed::ComputedAccountDefinition* definition : computedAccounts.definitions()) {
        out << encodeComputedDefinition(definition->name(), definition->formulaSource());
    }
}

} // namespace detail

namespace {

// ---------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------

std::vector<std::string> readAllLines(std::istream& in) {
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }
    return lines;
}

// The reading side of isSafeUnquotedField(): an account code or computed
// account name read back must be one save() could write, else a loaded
// session (or a replayed write-ahead log) could reach a state that can
// never be saved again. Only a corrupted or hand-edited file can fail
// this -- e.g. a quoted "10 00" read as an account code.
const std::string& requireUnquotedField(const std::string& token, const char* what, std::size_t lineNumber) {
    if (!isSafeUnquotedField(token)) {
        throw PersistenceFormatException(std::string(what) + " '" + token + "' at line " + std::to_string(lineNumber)
                                         + " contains whitespace or '\"'");
    }
    return token;
}

void parseAccountRecord(const std::vector<std::string>& tokens, std::size_t lineNumber, domain::ChartOfAccounts& chart,
                        const ledger::Ledger& ledger) {
    if (tokens.size() < 2) {
        throw PersistenceFormatException("malformed ACCOUNT record at line " + std::to_string(lineNumber));
    }
    const std::string& kind = tokens[1];
    if (kind == "ROOT") {
        if (tokens.size() != 5) {
            throw PersistenceFormatException("malformed ACCOUNT ROOT record at line " + std::to_string(lineNumber));
        }
        const domain::AccountType type = tokenToAccountType(tokens[3], lineNumber);
        chart.addRootAccount(domain::AccountCode(requireUnquotedField(tokens[2], "AccountCode", lineNumber)), tokens[4],
                             type);
    } else if (kind == "CHILD") {
        if (tokens.size() != 5) {
            throw PersistenceFormatException("malformed ACCOUNT CHILD record at line " + std::to_string(lineNumber));
        }
        domain::Account* parent = chart.findByCode(domain::AccountCode(tokens[2]));
        if (parent == nullptr) {
            throw PersistenceFormatException("ACCOUNT CHILD references unknown parent AccountCode '" + tokens[2]
                                              + "' at line " + std::to_string(lineNumber));
        }
        // save() always writes every ACCOUNT record before any ENTRY, so a
        // genuine snapshot never trips this; a hand-edited file that
        // declares a child under an already-replayed posting target is
        // rejected exactly as the live CLI would reject it.
        posting::addChildAccount(chart, ledger, *parent,
                                 domain::AccountCode(requireUnquotedField(tokens[3], "AccountCode", lineNumber)),
                                 tokens[4]);
    } else {
        throw PersistenceFormatException("unknown ACCOUNT kind '" + kind + "' at line " + std::to_string(lineNumber));
    }
}

// Consumes the DEBIT/CREDIT continuation lines belonging to one ENTRY
// record, advancing *index past them. A line whose first token is not
// exactly "DEBIT" or "CREDIT" (including a blank line, or a mistyped
// token) ends the entry's line collection without being consumed --
// the outer loop re-examines it and reports it as an unrecognized record
// if it is not itself a valid top-level record.
std::vector<domain::JournalEntryLine> parseEntryLines(const std::vector<std::string>& lines, std::size_t& index,
                                                        const domain::ChartOfAccounts& chart,
                                                        const domain::Currency& currency) {
    std::vector<domain::JournalEntryLine> result;
    while (index < lines.size()) {
        const std::string& rawLine = lines[index];
        if (isBlank(rawLine)) {
            break;
        }
        // Leading whitespace is the structural signal that this line
        // belongs to the current entry (see writeSnapshot(): DEBIT/CREDIT
        // lines are always written indented, top-level records never
        // are). An unindented line ends the entry's line collection
        // without being consumed, letting the outer loop reinterpret it
        // as the next top-level record. An *indented* line that isn't
        // exactly DEBIT/CREDIT is unambiguously a corrupted entry line,
        // not a plausible new top-level record -- reported here, rather
        // than silently treated as "not part of this entry" and left to
        // surface only indirectly as a too-few-lines domain exception.
        if (std::isspace(static_cast<unsigned char>(rawLine.front())) == 0) {
            break;
        }
        const std::size_t lineNumber = index + 1;
        std::vector<std::string> tokens = tokenizeRecordLine(rawLine, lineNumber);
        if (tokens.empty()) {
            break;
        }
        if (tokens[0] != "DEBIT" && tokens[0] != "CREDIT") {
            throw PersistenceFormatException("expected DEBIT or CREDIT at line " + std::to_string(lineNumber)
                                              + ", found '" + tokens[0] + "'");
        }
        if (tokens.size() != 3) {
            throw PersistenceFormatException("malformed " + tokens[0] + " record at line "
                                              + std::to_string(lineNumber));
        }
        const domain::AccountCode code(tokens[1]);
        const domain::Account* account = chart.findByCode(code);
        if (account == nullptr) {
            throw posting::AccountNotFoundException("No account found for AccountCode " + code.value());
        }
        const std::int64_t minorUnits = parseInt64Field(tokens[2], "money amount", lineNumber);
        const domain::Money amount = domain::Money::ofMinorUnits(minorUnits, currency);
        result.push_back(tokens[0] == "DEBIT" ? domain::JournalEntryLine::debit(account->id(), amount)
                                               : domain::JournalEntryLine::credit(account->id(), amount));
        ++index;
    }
    return result;
}

// ---------------------------------------------------------------------
// Loading, one helper per record kind (see load() for the overall order)
// ---------------------------------------------------------------------

void skipBlankLines(const std::vector<std::string>& lines, std::size_t& index) {
    while (index < lines.size() && isBlank(lines[index])) {
        ++index;
    }
}

// The "LEDGERCORE-SNAPSHOT v<N>" header: returns N, a supported version.
std::int64_t readHeaderVersion(const std::vector<std::string>& lines, std::size_t& index) {
    skipBlankLines(lines, index);
    if (index >= lines.size()) {
        throw PersistenceFormatException("empty file: missing header");
    }
    const std::string& headerLine = lines[index];
    if (headerLine.rfind(kHeaderPrefix, 0) != 0) {
        throw PersistenceFormatException("missing or malformed header at line " + std::to_string(index + 1));
    }
    const std::string versionText = headerLine.substr(std::char_traits<char>::length(kHeaderPrefix));
    const std::int64_t version = parseInt64Field(versionText, "header version", index + 1);
    if (version < kFormatVersionV1 || version > kLatestFormatVersion) {
        throw PersistenceVersionException("unsupported snapshot version: " + versionText);
    }
    ++index;
    return version;
}

domain::Currency readCurrency(const std::vector<std::string>& lines, std::size_t& index) {
    skipBlankLines(lines, index);
    if (index >= lines.size()) {
        throw PersistenceFormatException("truncated file: missing CURRENCY record");
    }
    const std::vector<std::string> currencyTokens = tokenizeRecordLine(lines[index], index + 1);
    if (currencyTokens.size() != 2 || currencyTokens[0] != "CURRENCY") {
        throw PersistenceFormatException("expected CURRENCY record at line " + std::to_string(index + 1));
    }
    ++index;
    return domain::Currency(currencyTokens[1]);
}

// tokens[3...] of an ENTRY or CLOSING record: [KEY <key>] [REVERSES <id>]
// [AT <nanoseconds>], in that order. Strict, so each posting has exactly
// one encoding. AT (the recorded time) requires v5; the others v4.
ledger::PostingMetadata parsePostingMetadata(const std::vector<std::string>& tokens, std::size_t lineNumber,
                                             std::int64_t version) {
    ledger::PostingMetadata metadata;
    std::size_t i = 3;
    if (i == tokens.size()) {
        return metadata;
    }
    const std::string where = tokens[0] + " record at line " + std::to_string(lineNumber);
    if (version < kFormatVersionWithMetadata) {
        throw PersistenceFormatException(where + " has posting metadata, which requires snapshot format v4");
    }
    if (tokens[i] == "KEY" && i + 1 < tokens.size()) {
        requireUnquotedField(tokens[i + 1], "idempotency key", lineNumber);
        metadata.idempotencyKey = ledger::IdempotencyKey(tokens[i + 1]);
        i += 2;
    }
    if (i < tokens.size() && tokens[i] == "REVERSES" && i + 1 < tokens.size()) {
        const std::int64_t id = parseInt64Field(tokens[i + 1], "REVERSES posting id", lineNumber);
        if (id <= 0) {
            throw PersistenceFormatException("REVERSES posting id at line " + std::to_string(lineNumber)
                                              + " must be positive");
        }
        metadata.reverses = ledger::PostingId(static_cast<std::uint64_t>(id));
        i += 2;
    }
    if (i < tokens.size() && tokens[i] == "AT" && i + 1 < tokens.size()) {
        if (version < kFormatVersionWithRecordedTime) {
            throw PersistenceFormatException(where + " has a recorded time, which requires snapshot format v5");
        }
        const std::int64_t nanos = parseInt64Field(tokens[i + 1], "AT recorded time", lineNumber);
        if (nanos < kMinSupportedNanos || nanos >= kEndOfSupportedNanos) {
            throw PersistenceFormatException("AT recorded time " + tokens[i + 1] + " at line "
                                              + std::to_string(lineNumber)
                                              + " is outside the supported range "
                                                "[1900-01-01T00:00:00Z, 2200-01-01T00:00:00Z)");
        }
        metadata.recordedAt = timePointFromNanos(nanos, "AT recorded time", lineNumber);
        i += 2;
    }
    if (i != tokens.size()) {
        throw PersistenceFormatException("malformed " + where
                                          + ": expected at most KEY <key>, then REVERSES <posting id>, then AT "
                                            "<recorded time>");
    }
    return metadata;
}

// An ENTRY or CLOSING record plus its DEBIT/CREDIT lines (consumed from
// lines at index), rebuilt through validated domain construction and
// replayed through posting::post(), which also re-checks a closing
// entry's shape.
void replayJournalRecord(const std::vector<std::string>& tokens, std::size_t lineNumber, std::int64_t version,
                         const std::vector<std::string>& lines, std::size_t& index, const domain::ChartOfAccounts& chart,
                         ledger::Ledger& ledger) {
    const std::string& recordType = tokens[0];
    const bool isClosing = recordType == "CLOSING";
    if (isClosing && version < kFormatVersionWithClosing) {
        throw PersistenceFormatException("CLOSING record at line " + std::to_string(lineNumber)
                                          + " requires snapshot format v2");
    }
    if (tokens.size() < 3) {
        throw PersistenceFormatException("malformed " + recordType + " record at line " + std::to_string(lineNumber));
    }
    const ledger::PostingMetadata metadata = parsePostingMetadata(tokens, lineNumber, version);
    const std::int64_t nanos = parseInt64Field(tokens[1], recordType + " date", lineNumber);
    if (nanos < kMinSupportedNanos || nanos >= kEndOfSupportedNanos) {
        throw PersistenceFormatException(recordType + " date " + tokens[1] + " at line " + std::to_string(lineNumber)
                                          + " is outside the supported range "
                                            "[1900-01-01T00:00:00Z, 2200-01-01T00:00:00Z)");
    }
    const std::chrono::system_clock::time_point date = timePointFromNanos(nanos, recordType + " date", lineNumber);
    const std::string& description = tokens[2];

    std::vector<domain::JournalEntryLine> entryLines = parseEntryLines(lines, index, chart, ledger.currency());
    const domain::JournalEntry entry = isClosing
                                           ? domain::JournalEntry::createClosing(date, description, std::move(entryLines))
                                           : domain::JournalEntry::create(date, description, std::move(entryLines));
    posting::post(entry, metadata, chart, ledger);
}

// A PERIOD record, validated now but applied only after the whole journal
// has been replayed (see applyPeriods()).
struct PendingPeriod {
    domain::Period period;
    bool closed;
};

// tokens[1] and tokens[2] of a PERIOD, DEFINE-PERIOD, or CLOSE-PERIOD
// record: start and end, in nanoseconds since the epoch.
domain::Period parsePeriodBounds(const std::vector<std::string>& tokens, std::size_t lineNumber) {
    const std::string& recordType = tokens[0];
    const std::int64_t startNanos = parseInt64Field(tokens[1], recordType + " start", lineNumber);
    const std::int64_t endNanos = parseInt64Field(tokens[2], recordType + " end", lineNumber);
    if (startNanos < kMinSupportedNanos || startNanos >= kEndOfSupportedNanos || endNanos <= kMinSupportedNanos
        || endNanos > kEndOfSupportedNanos) {
        throw PersistenceFormatException(recordType + " bounds at line " + std::to_string(lineNumber)
                                          + " are outside the supported date range");
    }
    // start >= end fails here (domain::InvalidPeriodException); overlaps
    // and duplicates fail when the period is applied.
    const std::chrono::system_clock::time_point start = timePointFromNanos(startNanos, recordType + " start", lineNumber);
    const std::chrono::system_clock::time_point end = timePointFromNanos(endNanos, recordType + " end", lineNumber);
    return domain::Period(start, end);
}

PendingPeriod parsePeriodRecord(const std::vector<std::string>& tokens, std::size_t lineNumber, std::int64_t version) {
    if (version < kFormatVersionWithPeriods) {
        throw PersistenceFormatException("PERIOD record at line " + std::to_string(lineNumber)
                                          + " requires snapshot format v3");
    }
    if (tokens.size() != 4) {
        throw PersistenceFormatException("malformed PERIOD record at line " + std::to_string(lineNumber));
    }
    const std::string& state = tokens[3];
    if (state != "OPEN" && state != "CLOSED") {
        throw PersistenceFormatException("unknown PERIOD state '" + state + "' at line " + std::to_string(lineNumber));
    }
    return PendingPeriod{parsePeriodBounds(tokens, lineNumber), state == "CLOSED"};
}

void defineComputedRecord(const std::vector<std::string>& tokens, std::size_t lineNumber,
                          computed::ComputedAccountRegistry& registry) {
    if (tokens.size() != 3) {
        throw PersistenceFormatException("malformed COMPUTED record at line " + std::to_string(lineNumber));
    }
    registry.define(formula::ComputedAccountName(requireUnquotedField(tokens[1], "computed account name", lineNumber)),
                    tokens[2]);
}

// Restores the final period state through the Ledger's own API, after the
// whole journal has been replayed with no period closed: overlapping or
// duplicate periods (ledger::AccountingPeriodOverlapException) fail
// exactly as they would live, and entries dated inside a now-closed
// period are legitimate history -- the format records only that the
// period is closed, which governs postings made after the load.
void applyPeriods(const std::vector<PendingPeriod>& pendingPeriods, ledger::Ledger& ledger) {
    for (const PendingPeriod& pending : pendingPeriods) {
        ledger.defineAccountingPeriod(pending.period);
    }
    for (const PendingPeriod& pending : pendingPeriods) {
        if (pending.closed) {
            ledger.closeAccountingPeriod(pending.period);
        }
    }
}

} // namespace

void save(const domain::ChartOfAccounts& chart, const ledger::Ledger& ledger,
          const computed::ComputedAccountRegistry& computedAccounts, const std::filesystem::path& path) {
    // Built and reported without narrowing the path: on Windows a narrow
    // std::string uses the active code page, which cannot represent every
    // file name a std::filesystem::path can.
    std::filesystem::path tempPath = path;
    tempPath += ".tmp";

    const auto removeTemp = [&tempPath]() noexcept {
        std::error_code removeError;
        std::filesystem::remove(tempPath, removeError);
    };

    {
        // Throws without creating anything if tempPath cannot be opened, so
        // whatever already occupies tempPath is never removed.
        detail::DurableFileWriter file(tempPath);
        try {
            std::ostream out(&file);
            detail::writeSnapshot(out, chart, ledger, computedAccounts);
            out.flush();
            if (!out) {
                throw PersistenceException("failed writing snapshot to temporary file: " + tempPath.u8string()
                                           + ": " + file.errorMessage());
            }
            file.commit();
        } catch (...) {
            file.abandon();  // close first: Windows cannot remove an open file
            removeTemp();
            throw;
        }
    }

    try {
        detail::replaceFileDurably(tempPath, path);
    } catch (...) {
        removeTemp();  // a no-op once the rename itself has succeeded
        throw;
    }
}

LoadedSession load(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        throw PersistenceException("cannot open file for reading: " + path.u8string());
    }
    return detail::readSnapshot(in);
}

namespace detail {

LoadedSession readSnapshot(std::istream& in) {
    const std::vector<std::string> lines = readAllLines(in);

    std::size_t index = 0;
    const std::int64_t version = readHeaderVersion(lines, index);
    const domain::Currency currency = readCurrency(lines, index);

    // Built in local objects: a failure anywhere below destroys them, and
    // no LoadedSession is ever produced.
    auto chart = std::make_unique<domain::ChartOfAccounts>();
    auto ledgerPtr = std::make_unique<ledger::Ledger>(currency);
    auto registry = std::make_unique<computed::ComputedAccountRegistry>();

    // A snapshot is a final-state snapshot: PERIOD records say which
    // periods exist and whether each is *currently* closed, not when it was
    // closed. So periods are collected as they are read and applied only
    // after every journal record has been replayed; where a PERIOD record
    // sits in the file carries no meaning.
    std::vector<PendingPeriod> pendingPeriods;

    while (true) {
        skipBlankLines(lines, index);
        if (index >= lines.size()) {
            break;
        }
        const std::size_t lineNumber = index + 1;
        const std::vector<std::string> tokens = tokenizeRecordLine(lines[index], lineNumber);
        ++index;
        if (tokens.empty()) {
            continue;
        }
        const std::string& recordType = tokens[0];

        if (recordType == "ACCOUNT") {
            parseAccountRecord(tokens, lineNumber, *chart, *ledgerPtr);
        } else if (recordType == "ENTRY" || recordType == "CLOSING") {
            replayJournalRecord(tokens, lineNumber, version, lines, index, *chart, *ledgerPtr);
        } else if (recordType == "PERIOD") {
            pendingPeriods.push_back(parsePeriodRecord(tokens, lineNumber, version));
        } else if (recordType == "COMPUTED") {
            defineComputedRecord(tokens, lineNumber, *registry);
        } else {
            throw PersistenceFormatException("unknown record type '" + recordType + "' at line "
                                              + std::to_string(lineNumber));
        }
    }

    applyPeriods(pendingPeriods, *ledgerPtr);
    return LoadedSession{std::move(chart), std::move(ledgerPtr), std::move(registry)};
}

void applyChange(const std::string& record, domain::ChartOfAccounts& chart, ledger::Ledger& ledger,
                 computed::ComputedAccountRegistry& computedAccounts) {
    std::istringstream in(record);
    const std::vector<std::string> lines = readAllLines(in);
    const std::vector<std::string> tokens =
        lines.empty() || isBlank(lines[0]) ? std::vector<std::string>{} : tokenizeRecordLine(lines[0], 1);
    if (tokens.empty()) {
        throw PersistenceFormatException("empty change record");
    }
    const std::string& recordType = tokens[0];

    // The record's extent is checked before anything is applied, so a
    // rejected record changes nothing. Only an entry continues past its
    // first line, and only with indented lines, which replayJournalRecord()
    // consumes in full (an indented line that is not DEBIT/CREDIT throws
    // there, before posting).
    const bool isJournalRecord = recordType == "ENTRY" || recordType == "CLOSING";
    for (std::size_t i = 1; i < lines.size(); ++i) {
        if (!isJournalRecord || isBlank(lines[i]) || std::isspace(static_cast<unsigned char>(lines[i].front())) == 0) {
            throw PersistenceFormatException("unexpected line " + std::to_string(i + 1)
                                              + " after the end of a change record");
        }
    }

    std::size_t index = 1;
    if (recordType == "ACCOUNT") {
        parseAccountRecord(tokens, 1, chart, ledger);
    } else if (recordType == "ENTRY" || recordType == "CLOSING") {
        replayJournalRecord(tokens, 1, kLatestFormatVersion, lines, index, chart, ledger);
    } else if (recordType == "DEFINE-PERIOD" || recordType == "CLOSE-PERIOD") {
        if (tokens.size() != 3) {
            throw PersistenceFormatException("malformed " + recordType + " record at line 1");
        }
        const domain::Period period = parsePeriodBounds(tokens, 1);
        if (recordType == "DEFINE-PERIOD") {
            ledger.defineAccountingPeriod(period);
        } else {
            ledger.closeAccountingPeriod(period);
        }
    } else if (recordType == "COMPUTED") {
        defineComputedRecord(tokens, 1, computedAccounts);
    } else {
        throw PersistenceFormatException("unknown change record type '" + recordType + "'");
    }
}

} // namespace detail

} // namespace ledgercore::persistence
