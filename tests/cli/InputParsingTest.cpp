#include "InputParsing.h"

#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include <chrono>
#include <string>

#include "CommandParser.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/Currency.h"
#include "ledgercore/domain/Money.h"

namespace {

using ledgercore::cli::CliUsageError;
using ledgercore::cli::parseAccountType;
using ledgercore::cli::parseAmount;
using ledgercore::cli::parseDate;
using ledgercore::domain::AccountType;
using ledgercore::domain::Currency;
using ledgercore::domain::Money;

Currency usd() {
    return Currency("USD");
}

// ---------------------------------------------------------------------
// parseAccountType
// ---------------------------------------------------------------------

TEST(InputParsingTest, ValidAccountTypeAsset) {
    EXPECT_EQ(parseAccountType("asset"), AccountType::Asset);
}

TEST(InputParsingTest, ValidAccountTypeIsCaseInsensitive) {
    EXPECT_EQ(parseAccountType("Liability"), AccountType::Liability);
    EXPECT_EQ(parseAccountType("EQUITY"), AccountType::Equity);
    EXPECT_EQ(parseAccountType("Revenue"), AccountType::Revenue);
    EXPECT_EQ(parseAccountType("eXpEnSe"), AccountType::Expense);
}

TEST(InputParsingTest, InvalidAccountTypeThrowsCliUsageError) {
    EXPECT_THROW(parseAccountType("not-a-type"), CliUsageError);
}

TEST(InputParsingTest, EmptyAccountTypeThrowsCliUsageError) {
    EXPECT_THROW(parseAccountType(""), CliUsageError);
}

// ---------------------------------------------------------------------
// parseAmount
// ---------------------------------------------------------------------

TEST(InputParsingTest, ValidWholeDollarAmount) {
    const Money amount = parseAmount("250", usd());
    EXPECT_EQ(amount, Money::fromMajorUnits(250, 0, usd()));
}

TEST(InputParsingTest, ValidTwoDecimalAmount) {
    const Money amount = parseAmount("250.00", usd());
    EXPECT_EQ(amount, Money::fromMajorUnits(250, 0, usd()));
}

TEST(InputParsingTest, ValidOneDecimalAmountTreatedAsTenths) {
    const Money amount = parseAmount("5.1", usd());
    EXPECT_EQ(amount, Money::fromMajorUnits(5, 10, usd()));
}

TEST(InputParsingTest, NegativeAmountBelowOneDollar) {
    const Money amount = parseAmount("-0.10", usd());
    EXPECT_EQ(amount, Money::fromMajorUnits(0, -10, usd()));
}

TEST(InputParsingTest, NegativeAmountAboveOneDollar) {
    const Money amount = parseAmount("-12.34", usd());
    EXPECT_EQ(amount, Money::fromMajorUnits(-12, -34, usd()));
}

TEST(InputParsingTest, MalformedAmountTwoDecimalPointsThrowsCliUsageError) {
    EXPECT_THROW(parseAmount("12.3.4", usd()), CliUsageError);
}

TEST(InputParsingTest, MalformedAmountNonNumericTextThrowsCliUsageError) {
    EXPECT_THROW(parseAmount("abc", usd()), CliUsageError);
}

TEST(InputParsingTest, MalformedAmountEmptyStringThrowsCliUsageError) {
    EXPECT_THROW(parseAmount("", usd()), CliUsageError);
}

TEST(InputParsingTest, MalformedAmountTooManyFractionalDigitsThrowsCliUsageError) {
    EXPECT_THROW(parseAmount("12.345", usd()), CliUsageError);
}

TEST(InputParsingTest, MalformedAmountBareMinusSignThrowsCliUsageError) {
    EXPECT_THROW(parseAmount("-", usd()), CliUsageError);
}

TEST(InputParsingTest, MalformedAmountTrailingDotThrowsCliUsageError) {
    EXPECT_THROW(parseAmount("12.", usd()), CliUsageError);
}

TEST(InputParsingTest, AmountWithTooManyDigitsToParseThrowsCliUsageError) {
    // 20 digits overflows std::int64_t during InputParsing's own digit
    // accumulation, before Money::fromMajorUnits() is ever reached.
    EXPECT_THROW(parseAmount("99999999999999999999.00", usd()), CliUsageError);
}

// ---------------------------------------------------------------------
// parseDate
// ---------------------------------------------------------------------

TEST(InputParsingTest, ValidDateParses) {
    const auto date = parseDate("2026-04-15");
    const auto nextDay = parseDate("2026-04-16");
    EXPECT_LT(date, nextDay);
}

TEST(InputParsingTest, AdjacentDatesAreExactlyTwentyFourHoursApart) {
    const auto day1 = parseDate("2026-04-01");
    const auto day2 = parseDate("2026-04-02");
    EXPECT_EQ(day2 - day1, std::chrono::hours(24));
}

TEST(InputParsingTest, InvalidDateWrongSeparatorThrowsCliUsageError) {
    EXPECT_THROW(parseDate("2026/04/15"), CliUsageError);
}

TEST(InputParsingTest, InvalidDateWrongLengthThrowsCliUsageError) {
    EXPECT_THROW(parseDate("26-04-15"), CliUsageError);
}

TEST(InputParsingTest, InvalidDateNonNumericThrowsCliUsageError) {
    EXPECT_THROW(parseDate("YYYY-MM-DD"), CliUsageError);
}

TEST(InputParsingTest, InvalidDateMonthOutOfRangeThrowsCliUsageError) {
    EXPECT_THROW(parseDate("2026-13-01"), CliUsageError);
}

TEST(InputParsingTest, InvalidDateDayOutOfRangeThrowsCliUsageError) {
    EXPECT_THROW(parseDate("2026-04-32"), CliUsageError);
}

TEST(InputParsingTest, InvalidDateEmptyStringThrowsCliUsageError) {
    EXPECT_THROW(parseDate(""), CliUsageError);
}

// Calendar validity: month-specific day counts and Gregorian leap years.
// An impossible day is rejected, never rolled into the next month.
TEST(InputParsingTest, ValidOrdinaryDatesParse) {
    EXPECT_NO_THROW(parseDate("2026-01-01"));
    EXPECT_NO_THROW(parseDate("2026-06-15"));
    EXPECT_NO_THROW(parseDate("2026-12-31"));
}

TEST(InputParsingTest, FebruaryTwentyEighthIsValidInAnyYear) {
    EXPECT_NO_THROW(parseDate("2026-02-28"));
    EXPECT_NO_THROW(parseDate("2024-02-28"));
}

TEST(InputParsingTest, FebruaryTwentyNinthIsValidOnlyInLeapYears) {
    EXPECT_NO_THROW(parseDate("2024-02-29"));  // divisible by 4
    EXPECT_NO_THROW(parseDate("2000-02-29"));  // divisible by 400
    EXPECT_THROW(parseDate("2026-02-29"), CliUsageError);
    EXPECT_THROW(parseDate("1900-02-29"), CliUsageError);  // divisible by 100, not 400
    EXPECT_THROW(parseDate("2100-02-29"), CliUsageError);
}

TEST(InputParsingTest, LeapDayIsExactlyOneDayAfterFebruaryTwentyEighth) {
    EXPECT_EQ(parseDate("2024-02-29") - parseDate("2024-02-28"), std::chrono::hours(24));
    EXPECT_EQ(parseDate("2024-03-01") - parseDate("2024-02-29"), std::chrono::hours(24));
}

TEST(InputParsingTest, FebruaryDaysBeyondMonthLengthAreRejected) {
    EXPECT_THROW(parseDate("2026-02-30"), CliUsageError);
    EXPECT_THROW(parseDate("2026-02-31"), CliUsageError);
    EXPECT_THROW(parseDate("2024-02-30"), CliUsageError);
}

TEST(InputParsingTest, ThirtyDayMonthsRejectTheThirtyFirst) {
    for (const char* month : {"04", "06", "09", "11"}) {
        EXPECT_NO_THROW(parseDate(std::string("2026-") + month + "-30")) << month;
        EXPECT_THROW(parseDate(std::string("2026-") + month + "-31"), CliUsageError) << month;
    }
}

TEST(InputParsingTest, ThirtyOneDayMonthsAcceptTheThirtyFirst) {
    for (const char* month : {"01", "03", "05", "07", "08", "10", "12"}) {
        EXPECT_NO_THROW(parseDate(std::string("2026-") + month + "-31")) << month;
    }
}

TEST(InputParsingTest, InvalidMonthAndDayZeroAreRejected) {
    EXPECT_THROW(parseDate("2026-00-10"), CliUsageError);
    EXPECT_THROW(parseDate("2026-13-01"), CliUsageError);
    EXPECT_THROW(parseDate("2026-04-00"), CliUsageError);
}

// Supported range: 1900-01-01 .. 2199-12-31 (the persistence format's
// range). Out-of-range dates must be rejected before any time_point
// conversion -- on a nanosecond system_clock, years past 2262 would
// otherwise overflow std::int64_t (checked under UBSan).
TEST(InputParsingTest, MinimumSupportedDateParsesToExpectedInstant) {
    const auto date = parseDate("1900-01-01");
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::seconds>(date.time_since_epoch()).count(), -2208988800);
}

TEST(InputParsingTest, MaximumSupportedDateParsesToExpectedInstant) {
    const auto date = parseDate("2199-12-31");
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::seconds>(date.time_since_epoch()).count(),
              7258118400 - 86400);
}

TEST(InputParsingTest, DateJustBeforeSupportedRangeThrowsCliUsageError) {
    EXPECT_THROW(parseDate("1899-12-31"), CliUsageError);
}

TEST(InputParsingTest, DateJustAfterSupportedRangeThrowsCliUsageError) {
    EXPECT_THROW(parseDate("2200-01-01"), CliUsageError);
}

TEST(InputParsingTest, FarOutOfRangeDatesThrowCliUsageError) {
    EXPECT_THROW(parseDate("2300-01-01"), CliUsageError);
    EXPECT_THROW(parseDate("9999-12-31"), CliUsageError);
    EXPECT_THROW(parseDate("0000-01-01"), CliUsageError);
    EXPECT_THROW(parseDate("1677-01-01"), CliUsageError);
}

TEST(InputParsingTest, FormatAmountIsTheInverseOfParseAmount) {
    using ledgercore::textinput::formatAmount;
    const ledgercore::domain::Currency usd("USD");
    for (const std::string text : {"0.00", "0.05", "12.50", "-0.10", "-250.00", "92233720368547758.07"}) {
        EXPECT_EQ(formatAmount(parseAmount(text, usd)), text);
    }
    EXPECT_EQ(formatAmount(ledgercore::domain::Money::ofMinorUnits(INT64_MIN, usd)), "-92233720368547758.08");
}

} // namespace
