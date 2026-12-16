#include "ledgercore/textinput/TextInput.h"

#include <cctype>
#include <exception>
#include <string>

#include "ledgercore/persistence/SessionStore.h"

namespace ledgercore::textinput {

namespace {

[[noreturn]] void rejectAmount(const std::string& text) {
    throw InvalidInputError("malformed amount: '" + text + "' (expected e.g. 250.00 or -0.10)");
}

[[noreturn]] void rejectDate(const std::string& text) {
    throw InvalidInputError("malformed date: '" + text + "' (expected YYYY-MM-DD)");
}

std::int64_t parseDigitsOrRejectAmount(const std::string& digits, const std::string& original) {
    if (digits.empty()) {
        rejectAmount(original);
    }
    for (char c : digits) {
        if (c < '0' || c > '9') {
            rejectAmount(original);
        }
    }
    try {
        return std::stoll(digits);
    } catch (const std::exception&) {
        rejectAmount(original);
    }
}

// Days from the civil (proleptic Gregorian) calendar date to the Unix
// epoch (1970-01-01), via Howard Hinnant's well-known days_from_civil
// algorithm, translated to signed 64-bit arithmetic throughout so it
// compiles cleanly under -Wconversion/-Wsign-conversion without mixing
// signed and unsigned operands.
std::int64_t daysFromCivil(std::int64_t y, std::int64_t m, std::int64_t d) noexcept {
    y -= (m <= 2) ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;                        // [0, 399]
    const std::int64_t mp = (m > 2) ? (m - 3) : (m + 9);            // [0, 11]
    const std::int64_t doy = (153 * mp + 2) / 5 + d - 1;            // [0, 365]
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy; // [0, 146096]
    return era * 146097 + doe - 719468;
}

// Proleptic Gregorian leap-year rule, matching daysFromCivil() above.
bool isLeapYear(std::int64_t year) noexcept {
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

// Precondition: 1 <= month <= 12.
std::int64_t daysInMonth(std::int64_t year, std::int64_t month) noexcept {
    switch (month) {
        case 2:
            return isLeapYear(year) ? 29 : 28;
        case 4:
        case 6:
        case 9:
        case 11:
            return 30;
        default:
            return 31;
    }
}

} // namespace

domain::AccountType parseAccountType(const std::string& text) {
    std::string lower;
    lower.reserve(text.size());
    for (char c : text) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    if (lower == "asset") {
        return domain::AccountType::Asset;
    }
    if (lower == "liability") {
        return domain::AccountType::Liability;
    }
    if (lower == "equity") {
        return domain::AccountType::Equity;
    }
    if (lower == "revenue") {
        return domain::AccountType::Revenue;
    }
    if (lower == "expense") {
        return domain::AccountType::Expense;
    }
    throw InvalidInputError("unknown account type: '" + text + "' (expected asset|liability|equity|revenue|expense)");
}

domain::AccountCode parseAccountCode(const std::string& text) {
    return domain::AccountCode(text);
}

domain::Currency parseCurrency(const std::string& text) {
    return domain::Currency(text);
}

domain::Money parseAmount(const std::string& text, const domain::Currency& currency) {
    if (text.empty()) {
        rejectAmount(text);
    }

    std::size_t index = 0;
    bool negative = false;
    if (text[0] == '-') {
        negative = true;
        index = 1;
    }
    if (index >= text.size()) {
        rejectAmount(text);
    }

    const std::size_t dot = text.find('.', index);
    std::string integerPart;
    std::string fractionalPart;
    if (dot == std::string::npos) {
        integerPart = text.substr(index);
    } else {
        integerPart = text.substr(index, dot - index);
        fractionalPart = text.substr(dot + 1);
        if (fractionalPart.find('.') != std::string::npos) {
            rejectAmount(text);
        }
        if (fractionalPart.empty() || fractionalPart.size() > 2) {
            rejectAmount(text);
        }
    }

    const std::int64_t majorMagnitude = parseDigitsOrRejectAmount(integerPart, text);
    std::int64_t minorMagnitude = 0;
    if (!fractionalPart.empty()) {
        minorMagnitude = parseDigitsOrRejectAmount(fractionalPart, text);
        if (fractionalPart.size() == 1) {
            minorMagnitude *= 10;
        }
    }

    const std::int64_t majorUnits = negative ? -majorMagnitude : majorMagnitude;
    const std::int64_t minorUnitsPart = negative ? -minorMagnitude : minorMagnitude;

    return domain::Money::fromMajorUnits(majorUnits, minorUnitsPart, currency);
}

std::chrono::system_clock::time_point parseDate(const std::string& text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        rejectDate(text);
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (text[i] < '0' || text[i] > '9') {
            rejectDate(text);
        }
    }

    std::int64_t year = 0;
    std::int64_t month = 0;
    std::int64_t day = 0;
    try {
        year = std::stoll(text.substr(0, 4));
        month = std::stoll(text.substr(5, 2));
        day = std::stoll(text.substr(8, 2));
    } catch (const std::exception&) {
        rejectDate(text);
    }

    if (month < 1 || month > 12 || day < 1 || day > 31) {
        rejectDate(text);
    }
    // daysFromCivil() would silently roll an impossible day forward
    // (2026-02-31 -> 2026-03-03), moving the entry into a different
    // period; reject it instead.
    if (day > daysInMonth(year, month)) {
        throw InvalidInputError("invalid calendar date: '" + text + "' (that month has only "
                            + std::to_string(daysInMonth(year, month)) + " days)");
    }

    // Range-check in whole seconds (days is at most ~3.65 million for a
    // four-digit year, so this product cannot overflow) *before* building
    // a time_point: converting days to system_clock::duration overflows
    // std::int64_t outside ~1677..2262 on platforms whose system_clock
    // counts nanoseconds. The bound is the persistence format's supported
    // range, so every date the CLI accepts can also be saved and reloaded.
    const std::int64_t days = daysFromCivil(year, month, day);
    const std::int64_t epochSeconds = days * 86400;
    if (epochSeconds < persistence::kMinSupportedDateEpochSeconds
        || epochSeconds >= persistence::kEndOfSupportedDatesEpochSeconds) {
        throw InvalidInputError("date out of supported range: '" + text + "' (supported: 1900-01-01 to 2199-12-31)");
    }
    using DaysDuration = std::chrono::duration<std::int64_t, std::ratio<86400>>;
    return std::chrono::system_clock::time_point{}
           + std::chrono::duration_cast<std::chrono::system_clock::duration>(DaysDuration(days));
}

std::string formatAmount(const domain::Money& amount) {
    const std::string text = amount.toString();  // "-12.50 USD"
    return text.substr(0, text.rfind(' '));
}

} // namespace ledgercore::textinput
