#pragma once

#include <chrono>
#include <stdexcept>
#include <string>

#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/Money.h"

namespace ledgercore::textinput {

// Text a user or client wrote that is not well formed: a malformed date
// or amount, an unknown account type. Deliberately not a
// ledgercore::LedgerException -- it never represents an accounting-rule
// violation, only a problem with how the input was written; front ends
// report the two differently (the CLI by exit code, the server by HTTP
// status). The CLI's own syntax errors are this type too (InvalidInputError).
class InvalidInputError : public std::runtime_error {
public:
    explicit InvalidInputError(const std::string& message) : std::runtime_error(message) {}
};

// The text-to-domain-type translations the front ends (CLI and server)
// share, so both accept exactly the same input.
// Each throws InvalidInputError for a syntax
// problem InputParsing itself detects; where the target domain type
// already validates its own shape (AccountCode, Currency), that type's
// constructor is called directly and its own ledgercore::LedgerException
// is left to propagate unchanged -- InputParsing never re-checks what the
// domain type already checks.

// "asset" | "liability" | "equity" | "revenue" | "expense", case
// insensitive. Throws InvalidInputError if text does not match one of these --
// AccountType has no domain-level string parser of its own to defer to.
domain::AccountType parseAccountType(const std::string& text);

// Passes straight through to domain::AccountCode's own constructor, which
// throws domain::InvalidAccountException for an empty code.
domain::AccountCode parseAccountCode(const std::string& text);

// Passes straight through to domain::Currency's own constructor, which
// throws domain::InvalidCurrencyException for a malformed ISO-4217 code.
domain::Currency parseCurrency(const std::string& text);

// A decimal amount such as "250.00" or "-0.10". Splits the text into a
// major-units integer and a minor-units integer (1 fractional digit is
// treated as tenths, 2 as hundredths) and calls
// domain::Money::fromMajorUnits() -- Money itself deliberately has no
// decimal-string parser (see Money.h), so the front ends own this. Throws
// InvalidInputError for a structurally malformed string (e.g. "12.3.4",
// "abc", more than two fractional digits); domain::Money::fromMajorUnits()
// itself may still throw domain::InvalidMoneyException or
// domain::MoneyOverflowException for a structurally valid but
// out-of-range amount, and that exception is left to propagate unchanged.
domain::Money parseAmount(const std::string& text, const domain::Currency& currency);

// "YYYY-MM-DD", interpreted as UTC midnight. Throws InvalidInputError for any
// shape that doesn't match (wrong length, non-digit characters, wrong
// separators, month outside 01-12, day outside 01-31), for a day that
// does not exist in that month (e.g. 2026-04-31, or 02-29 outside a
// Gregorian leap year) -- never normalized into the following month --
// or for a date
// outside the persistence format's supported range, 1900-01-01 through
// 2199-12-31 (see persistence::kMinSupportedDateEpochSeconds) -- checked
// before any time_point conversion, never clamped. JournalEntry::date()
// is a bare std::chrono::system_clock::time_point with no domain-level
// string parser to defer to, by that type's own documented design.
std::chrono::system_clock::time_point parseDate(const std::string& text);

// The inverse of parseAmount() for the amount alone: "-12.50", no
// currency.
std::string formatAmount(const domain::Money& amount);

} // namespace ledgercore::textinput
