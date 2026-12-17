#include "ledgercore/server/Api.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "ledgercore/domain/Account.h"
#include "ledgercore/domain/AccountCode.h"
#include "ledgercore/domain/AccountType.h"
#include "ledgercore/domain/DateFormatting.h"
#include "ledgercore/domain/DomainExceptions.h"
#include "ledgercore/domain/JournalEntry.h"
#include "ledgercore/domain/JournalEntryLine.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/ledger/IdempotencyKey.h"
#include "ledgercore/ledger/LedgerExceptions.h"
#include "ledgercore/ledger/PostedJournalEntry.h"
#include "ledgercore/ledger/PostingId.h"
#include "ledgercore/ledger/PostingMetadata.h"
#include "ledgercore/persistence/PersistenceExceptions.h"
#include "ledgercore/posting/PostingEngine.h"
#include "ledgercore/posting/PostingExceptions.h"
#include "ledgercore/service/LedgerService.h"
#include "ledgercore/textinput/TextInput.h"
#include "ledgercore/trialbalance/TrialBalance.h"

namespace ledgercore::server {

namespace {

using nlohmann::json;

constexpr std::size_t kDefaultPageSize = 100;
constexpr std::size_t kMaxPageSize = 1000;

// A failure reported to the client exactly as given.
class ApiError : public std::runtime_error {
public:
    ApiError(int status, std::string code, const std::string& message, std::string allow = {})
        : std::runtime_error(message), status_(status), code_(std::move(code)), allow_(std::move(allow)) {}

    int status() const noexcept { return status_; }
    const std::string& code() const noexcept { return code_; }
    const std::string& allow() const noexcept { return allow_; }  // for 405: the methods allowed

private:
    int status_;
    std::string code_;
    std::string allow_;
};

[[noreturn]] void badRequest(const std::string& message) {
    throw ApiError(400, "invalid_request", message);
}

[[noreturn]] void notFound(const std::string& message) {
    throw ApiError(404, "not_found", message);
}

// Text from the ledger (names, descriptions) is arbitrary bytes; a
// sequence that is not UTF-8 is replaced rather than failing the
// response.
std::string dump(const json& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

HttpResponse respond(int status, const json& body) {
    HttpResponse response;
    response.status = status;
    response.body = dump(body);
    return response;
}

HttpResponse errorResponse(int status, const std::string& code, const std::string& message) {
    return respond(status, json{{"error", {{"code", code}, {"message", message}}}});
}

// --- Reading requests -----------------------------------------------------

bool isJsonContentType(const std::optional<std::string>& contentType) {
    if (!contentType) {
        return false;
    }
    std::string mediaType = contentType->substr(0, contentType->find(';'));
    mediaType.erase(std::remove_if(mediaType.begin(), mediaType.end(),
                                   [](unsigned char c) { return std::isspace(c) != 0; }),
                    mediaType.end());
    std::transform(mediaType.begin(), mediaType.end(), mediaType.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return mediaType == "application/json";
}

json parseBody(const HttpRequest& request) {
    if (!isJsonContentType(request.contentType)) {
        throw ApiError(415, "unsupported_media_type", "the request body must be JSON (Content-Type: application/json)");
    }
    json body = json::parse(request.body, nullptr, /*allow_exceptions=*/false);
    if (body.is_discarded()) {
        badRequest("the request body is not valid JSON");
    }
    if (!body.is_object()) {
        badRequest("the request body must be a JSON object");
    }
    return body;
}

void allowOnly(const json& object, std::initializer_list<const char*> names, const std::string& where) {
    for (const auto& item : object.items()) {
        const bool known = std::any_of(names.begin(), names.end(), [&](const char* name) { return item.key() == name; });
        if (!known) {
            badRequest("unknown field '" + item.key() + "'" + where);
        }
    }
}

void allowOnlyQuery(const HttpRequest& request, std::initializer_list<const char*> names) {
    for (const auto& parameter : request.query) {
        const std::string& name = parameter.first;
        const bool known = std::any_of(names.begin(), names.end(), [&](const char* allowed) { return name == allowed; });
        if (!known) {
            badRequest("unknown query parameter '" + name + "'");
        }
    }
}

// A present, non-null member, or nullptr.
const json* member(const json& object, const char* name) {
    const auto it = object.find(name);
    return it == object.end() || it->is_null() ? nullptr : &*it;
}

std::optional<std::string> optionalString(const json& object, const char* name, const std::string& where = "") {
    const json* value = member(object, name);
    if (value == nullptr) {
        return std::nullopt;
    }
    if (!value->is_string()) {
        badRequest(std::string("field '") + name + "'" + where + " must be a string");
    }
    return value->get<std::string>();
}

std::string requiredString(const json& object, const char* name, const std::string& where = "") {
    std::optional<std::string> value = optionalString(object, name, where);
    if (!value) {
        badRequest(std::string("missing field '") + name + "'" + where);
    }
    return std::move(*value);
}

// Runs a conversion of client text into a domain value; a value the
// domain rejects (an empty account code, an out-of-range amount, a
// malformed key) is a malformed request, not a refused change.
template <typename Convert>
auto fromInput(Convert&& convert) {
    try {
        return std::forward<Convert>(convert)();
    } catch (const textinput::InvalidInputError& e) {
        badRequest(e.what());
    } catch (const LedgerException& e) {
        badRequest(e.what());
    }
}

domain::AccountCode accountCode(const std::string& text) {
    return fromInput([&] { return domain::AccountCode(text); });
}

std::chrono::system_clock::time_point date(const std::string& text) {
    return fromInput([&] { return textinput::parseDate(text); });
}

ledger::IdempotencyKey requiredIdempotencyKey(const HttpRequest& request) {
    if (!request.idempotencyKey) {
        badRequest("an Idempotency-Key header is required: it makes the request safe to retry");
    }
    return fromInput([&] { return ledger::IdempotencyKey(*request.idempotencyKey); });
}

// A positive decimal entry number, as a path segment; anything else
// names no entry.
ledger::PostingId entryId(const std::string& text) {
    const bool digitsOnly =
        !text.empty() && text.size() <= 19 && text.find_first_not_of("0123456789") == std::string::npos;
    const std::uint64_t value = digitsOnly ? std::stoull(text) : 0;
    if (value == 0) {
        notFound("no entry " + text);
    }
    return ledger::PostingId(value);
}

// limit=0 would return an empty page that points at itself: a client
// paging through would never finish. Hence a minimum.
std::size_t pageParameter(const HttpRequest& request, const char* name, std::size_t defaultValue, std::size_t min,
                          std::size_t max) {
    const auto it = request.query.find(name);
    if (it == request.query.end()) {
        return defaultValue;
    }
    const std::string& text = it->second;
    const bool digitsOnly =
        !text.empty() && text.size() <= 19 && text.find_first_not_of("0123456789") == std::string::npos;
    if (!digitsOnly) {
        badRequest(std::string("query parameter '") + name + "' must be a non-negative integer");
    }
    const std::uint64_t value = std::stoull(text);
    if (value < min || value > max) {
        badRequest(std::string("query parameter '") + name + "' must be from " + std::to_string(min) + " to "
                   + std::to_string(max));
    }
    return static_cast<std::size_t>(value);
}

// --- Writing responses ----------------------------------------------------

const char* typeName(domain::AccountType type) {
    switch (type) {
        case domain::AccountType::Asset:
            return "asset";
        case domain::AccountType::Liability:
            return "liability";
        case domain::AccountType::Equity:
            return "equity";
        case domain::AccountType::Revenue:
            return "revenue";
        case domain::AccountType::Expense:
            return "expense";
    }
    return "unknown";
}

// A recorded time as fixed-width RFC 3339 UTC with microseconds
// ("2026-12-17T10:11:12.123456Z"): every value the same shape, so they
// sort as strings. (formatUtc() shortens whole seconds and midnights.)
std::string recordedTime(std::chrono::system_clock::time_point instant) {
    using std::chrono::microseconds;
    using std::chrono::seconds;
    const microseconds sinceEpoch = std::chrono::floor<microseconds>(instant.time_since_epoch());
    const seconds wholeSeconds = std::chrono::floor<seconds>(sinceEpoch);
    std::string text = domain::formatUtc(std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(wholeSeconds)});
    if (text.size() == 10) {  // "YYYY-MM-DD": midnight
        text += "T00:00:00";
    } else {
        text.pop_back();  // the 'Z'
    }
    const std::string micros = std::to_string((sinceEpoch - wholeSeconds).count());
    return text + "." + std::string(6 - micros.size(), '0') + micros + "Z";
}

std::string amount(const domain::Money& money) {
    return textinput::formatAmount(money);
}

// Percent-encodes everything but RFC 3986 unreserved characters, for an
// account code in a Location header.
std::string encodePathSegment(const std::string& text) {
    static const char* const kHex = "0123456789ABCDEF";
    std::string encoded;
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (std::isalnum(byte) != 0 || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded.push_back(c);
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[byte >> 4U]);
            encoded.push_back(kHex[byte & 0x0FU]);
        }
    }
    return encoded;
}

// An account's balance in its normal-balance terms (positive: a debit
// balance for an asset or expense, a credit balance for the others); a
// group's is the sum of its children's, which share its type.
domain::Money balanceOf(const domain::Account& account, const ledger::Ledger& ledger) {
    domain::Money total = ledger.balance(account.id());
    for (const domain::Account* child : account.children()) {
        total = total + balanceOf(*child, ledger);
    }
    return total;
}

json accountJson(const domain::Account& account, const ledger::Ledger& ledger) {
    return json{
        {"code", account.code().value()},
        {"name", account.name()},
        {"type", typeName(account.type())},
        {"parent", account.parent() == nullptr ? json(nullptr) : json(account.parent()->code().value())},
        {"group", !account.isLeaf()},
        {"balance", amount(balanceOf(account, ledger))},
    };
}

json entryJson(const ledger::PostedJournalEntry& posted, const service::LedgerService::View& view) {
    const domain::JournalEntry& entry = posted.entry();
    json lines = json::array();
    for (const domain::JournalEntryLine& line : entry.lines()) {
        const domain::Account* account = view.chart.findById(line.accountId());
        lines.push_back(json{
            {"account", account == nullptr ? std::string("?") : account->code().value()},
            {line.isDebit() ? "debit" : "credit", amount(line.amount())},
        });
    }
    json result{
        {"id", posted.id().value()},
        {"date", domain::formatUtc(entry.date())},
        {"description", entry.description()},
        {"kind", entry.isClosing() ? "closing" : "standard"},
        {"lines", std::move(lines)},
    };
    // When the ledger recorded it (durable: the same after a restart), or
    // null if unknown -- an entry saved before LedgerCore recorded times.
    const std::optional<std::chrono::system_clock::time_point>& recordedAt = posted.recordedAt();
    result["recorded_at"] = recordedAt ? json(recordedTime(*recordedAt)) : json(nullptr);
    if (const std::optional<ledger::IdempotencyKey>& key = posted.idempotencyKey()) {
        result["idempotency_key"] = key->value();
    }
    if (const std::optional<ledger::PostingId> original = posted.reverses()) {
        result["reverses"] = original->value();
    }
    if (const std::optional<ledger::PostingId> reversal = view.ledger.reversalOf(posted.id())) {
        result["reversed_by"] = reversal->value();
    }
    return result;
}

json entryById(const service::LedgerService& service, ledger::PostingId id) {
    return service.read([id](const service::LedgerService::View& view) {
        const ledger::PostedJournalEntry* posted = view.ledger.findPosting(id);
        if (posted == nullptr) {
            notFound("no entry " + std::to_string(id.value()));
        }
        return entryJson(*posted, view);
    });
}

// 201 with a Location for a new posting; 200 marked Idempotent-Replayed
// for a retry of one already made -- with the same body either way.
HttpResponse postingResponse(const service::LedgerService& service, const posting::PostingOutcome& outcome) {
    HttpResponse response = respond(outcome.replayed ? 200 : 201, entryById(service, outcome.id));
    if (outcome.replayed) {
        response.headers.emplace_back("Idempotent-Replayed", "true");
    } else {
        response.headers.emplace_back("Location", "/v1/entries/" + std::to_string(outcome.id.value()));
    }
    return response;
}

// --- Endpoints ------------------------------------------------------------

HttpResponse listAccounts(const service::LedgerService& service) {
    return respond(200, service.read([](const service::LedgerService::View& view) {
        json accounts = json::array();
        view.chart.forEachAccountPreOrder([&](const domain::Account& account, std::size_t) {
            accounts.push_back(accountJson(account, view.ledger));
        });
        return json{{"currency", view.ledger.currency().code()}, {"accounts", std::move(accounts)}};
    }));
}

json accountByCode(const service::LedgerService& service, const domain::AccountCode& code) {
    return service.read([&code](const service::LedgerService::View& view) {
        const domain::Account* account = view.chart.findByCode(code);
        if (account == nullptr) {
            notFound("no account " + code.value());
        }
        return accountJson(*account, view.ledger);
    });
}

HttpResponse addAccount(service::LedgerService& service, const HttpRequest& request) {
    const json body = parseBody(request);
    allowOnly(body, {"code", "name", "type", "parent"}, "");
    domain::AccountCode code = accountCode(requiredString(body, "code"));
    std::string name = requiredString(body, "name");
    const std::optional<std::string> type = optionalString(body, "type");
    const std::optional<std::string> parent = optionalString(body, "parent");
    if (type.has_value() == parent.has_value()) {
        badRequest("give exactly one of 'type' (a root account) or 'parent' (a child, which takes its parent's type)");
    }
    if (type) {
        const domain::AccountType accountType = fromInput([&] { return textinput::parseAccountType(*type); });
        service.addRootAccount(code, std::move(name), accountType);
    } else {
        const domain::AccountCode parentCode = accountCode(*parent);
        service.addChildAccount(parentCode, code, std::move(name));
    }
    HttpResponse response = respond(201, accountByCode(service, code));
    response.headers.emplace_back("Location", "/v1/accounts/" + encodePathSegment(code.value()));
    return response;
}

struct LineRequest {
    domain::AccountCode account;
    bool isDebit;
    std::string amount;
};

std::vector<LineRequest> lineRequests(const json& body) {
    const json* lines = member(body, "lines");
    if (lines == nullptr) {
        badRequest("missing field 'lines'");
    }
    if (!lines->is_array()) {
        badRequest("field 'lines' must be an array");
    }
    std::vector<LineRequest> result;
    result.reserve(lines->size());
    for (std::size_t i = 0; i < lines->size(); ++i) {
        const std::string where = " in lines[" + std::to_string(i) + "]";
        const json& line = (*lines)[i];
        if (!line.is_object()) {
            badRequest("lines[" + std::to_string(i) + "] must be an object");
        }
        allowOnly(line, {"account", "debit", "credit"}, where);
        const std::optional<std::string> debit = optionalString(line, "debit", where);
        const std::optional<std::string> credit = optionalString(line, "credit", where);
        if (debit.has_value() == credit.has_value()) {
            badRequest("give exactly one of 'debit' or 'credit'" + where);
        }
        result.push_back(LineRequest{accountCode(requiredString(line, "account", where)), debit.has_value(),
                                     debit ? *debit : *credit});
    }
    return result;
}

HttpResponse postEntry(service::LedgerService& service, const HttpRequest& request) {
    ledger::PostingMetadata metadata;
    metadata.idempotencyKey = requiredIdempotencyKey(request);
    const json body = parseBody(request);
    allowOnly(body, {"date", "description", "lines"}, "");
    const std::chrono::system_clock::time_point entryDate = date(requiredString(body, "date"));
    std::string description = optionalString(body, "description").value_or("");
    const std::vector<LineRequest> requested = lineRequests(body);

    // Account codes resolve to ids under a read lock. Accounts are never
    // removed, so the ids stay valid; whatever else may change before
    // the posting (an account becoming a group, say) the posting engine
    // checks again under the change lock.
    std::vector<domain::JournalEntryLine> lines = service.read([&](const service::LedgerService::View& view) {
        std::vector<domain::JournalEntryLine> resolved;
        resolved.reserve(requested.size());
        for (const LineRequest& line : requested) {
            const domain::Account* account = view.chart.findByCode(line.account);
            if (account == nullptr) {
                throw posting::AccountNotFoundException("No account found with code " + line.account.value());
            }
            const domain::Money money =
                fromInput([&] { return textinput::parseAmount(line.amount, view.ledger.currency()); });
            resolved.push_back(line.isDebit ? domain::JournalEntryLine::debit(account->id(), money)
                                            : domain::JournalEntryLine::credit(account->id(), money));
        }
        return resolved;
    });

    const domain::JournalEntry entry = domain::JournalEntry::create(entryDate, std::move(description), std::move(lines));
    return postingResponse(service, service.submit(entry, metadata));
}

HttpResponse listEntries(const service::LedgerService& service, const HttpRequest& request) {
    allowOnlyQuery(request, {"after", "limit"});
    const std::size_t after = pageParameter(request, "after", 0, 0, SIZE_MAX);
    const std::size_t limit = pageParameter(request, "limit", kDefaultPageSize, 1, kMaxPageSize);
    return respond(200, service.read([after, limit](const service::LedgerService::View& view) {
        // Entry n is postedEntries()[n - 1]: ids are dense and ordered.
        const std::vector<ledger::PostedJournalEntry>& all = view.ledger.postedEntries();
        json entries = json::array();
        std::size_t next = std::min(after, all.size());
        for (; next < all.size() && entries.size() < limit; ++next) {
            entries.push_back(entryJson(all[next], view));
        }
        const bool more = next < all.size();
        return json{{"entries", std::move(entries)}, {"next_after", more ? json(next) : json(nullptr)}};
    }));
}

HttpResponse reverseEntry(service::LedgerService& service, const HttpRequest& request, ledger::PostingId original) {
    ledger::IdempotencyKey key = requiredIdempotencyKey(request);
    const json body = parseBody(request);
    allowOnly(body, {"date", "description"}, "");
    const std::chrono::system_clock::time_point reversalDate = date(requiredString(body, "date"));
    std::string description =
        optionalString(body, "description").value_or("Reversal of entry #" + std::to_string(original.value()));
    return postingResponse(service, service.reverse(original, reversalDate, std::move(description), std::move(key)));
}

HttpResponse trialBalance(const service::LedgerService& service, const HttpRequest& request) {
    allowOnlyQuery(request, {"as_of"});
    std::optional<std::chrono::system_clock::time_point> asOf;
    if (const auto it = request.query.find("as_of"); it != request.query.end()) {
        asOf = date(it->second);
    }
    return respond(200, service.read([&asOf](const service::LedgerService::View& view) {
        const trialbalance::TrialBalance balance =
            asOf ? trialbalance::TrialBalance::generateAsOf(view.chart, view.ledger, *asOf)
                 : trialbalance::TrialBalance::generate(view.chart, view.ledger);
        json lines = json::array();
        for (const trialbalance::TrialBalanceLine& line : balance.lines()) {
            lines.push_back(json{
                {"account", line.accountCode().value()},
                {"name", line.accountName()},
                {"type", typeName(line.accountType())},
                {"debit", amount(line.debit())},
                {"credit", amount(line.credit())},
            });
        }
        return json{
            {"currency", balance.currency().code()},
            {"as_of", asOf ? json(domain::formatUtc(*asOf)) : json(nullptr)},
            {"lines", std::move(lines)},
            {"total_debits", amount(balance.totalDebits())},
            {"total_credits", amount(balance.totalCredits())},
        };
    }));
}

// --- Routing --------------------------------------------------------------

std::vector<std::string> split(const std::string& path) {
    std::vector<std::string> segments;
    std::size_t start = 1;  // past the leading '/'
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        segments.push_back(path.substr(start, end - start));
        start = end + 1;
    }
    return segments;
}

[[noreturn]] void methodNotAllowed(const std::string& allowed) {
    throw ApiError(405, "method_not_allowed", "use " + allowed, allowed);
}

void requireMethod(const HttpRequest& request, const char* method) {
    if (request.method != method) {
        methodNotAllowed(method);
    }
}

void noQuery(const HttpRequest& request) {
    allowOnlyQuery(request, {});
}

} // namespace

Api::Api(service::LedgerService& service, std::function<void(const std::string&)> log)
    : service_(service), log_(std::move(log)) {}

HttpResponse Api::handle(const HttpRequest& request) const {
    try {
        return route(request);
    } catch (const ApiError& e) {
        HttpResponse response = errorResponse(e.status(), e.code(), e.what());
        if (!e.allow().empty()) {
            response.headers.emplace_back("Allow", e.allow());
        }
        return response;
    } catch (const service::ServiceUnavailableException& e) {
        return errorResponse(503, "unavailable", e.what());
    } catch (const persistence::PersistenceException& e) {
        // Still serving: the change was refused before anything was
        // logged (say, an account code the format cannot store), so
        // nothing changed. Otherwise a log write or sync failed and the
        // outcome is unknown -- the key makes the retry safe: it is either
        // replayed or made.
        if (service_.serving()) {
            return errorResponse(422, "rejected", e.what());
        }
        return errorResponse(503, "unavailable",
                             "the change could not be recorded durably and its outcome is unknown; "
                             "retry it with the same Idempotency-Key");
    } catch (const textinput::InvalidInputError& e) {
        return errorResponse(400, "invalid_request", e.what());
    } catch (const ledger::InvalidIdempotencyKeyException& e) {
        return errorResponse(400, "invalid_request", e.what());
    } catch (const posting::IdempotencyKeyReusedException& e) {
        return errorResponse(409, "idempotency_key_reused", e.what());
    } catch (const posting::PostingAlreadyReversedException& e) {
        return errorResponse(409, "already_reversed", e.what());
    } catch (const domain::DuplicateAccountCodeException& e) {
        return errorResponse(409, "account_exists", e.what());
    } catch (const posting::UnknownPostingException& e) {
        return errorResponse(404, "not_found", e.what());
    } catch (const posting::AccountNotFoundException& e) {
        return errorResponse(422, "unknown_account", e.what());
    } catch (const domain::UnbalancedJournalEntryException& e) {
        return errorResponse(422, "unbalanced_entry", e.what());
    } catch (const posting::ClosedPeriodPostingException& e) {
        return errorResponse(422, "period_closed", e.what());
    } catch (const posting::InvalidPostingTargetException& e) {
        return errorResponse(422, "invalid_posting_target", e.what());
    } catch (const posting::InvalidReversalException& e) {
        return errorResponse(422, "invalid_reversal", e.what());
    } catch (const domain::MoneyOverflowException& e) {
        return errorResponse(422, "amount_out_of_range", e.what());
    } catch (const LedgerException& e) {
        return errorResponse(422, "rejected", e.what());
    } catch (const std::exception& e) {
        if (log_) {
            log_(std::string("internal error: ") + request.method + " " + request.path + ": " + e.what());
        }
        return errorResponse(500, "internal", "internal error");
    } catch (...) {
        if (log_) {
            log_("internal error: " + request.method + " " + request.path + ": unknown exception");
        }
        return errorResponse(500, "internal", "internal error");
    }
}

HttpResponse Api::route(const HttpRequest& request) const {
    const std::vector<std::string> segments = split(request.path);
    const std::size_t n = segments.size();

    if (n == 1 && segments[0] == "healthz") {
        requireMethod(request, "GET");
        noQuery(request);
        return respond(200, json{{"status", "ok"}});
    }
    if (n == 1 && segments[0] == "readyz") {
        requireMethod(request, "GET");
        noQuery(request);
        return service_.serving() ? respond(200, json{{"status", "ready"}})
                                  : respond(503, json{{"status", "unavailable"}});
    }
    if (n >= 2 && segments[0] == "v1" && segments[1] == "accounts") {
        if (n == 2) {
            noQuery(request);
            if (request.method == "GET") {
                return listAccounts(service_);
            }
            if (request.method == "POST") {
                return addAccount(service_, request);
            }
            methodNotAllowed("GET, POST");
        }
        // Everything after "/v1/accounts/" is the code: a code may itself
        // contain '/', percent-encoded in the request.
        const std::string prefix = "/v1/accounts/";
        requireMethod(request, "GET");
        noQuery(request);
        const std::string code = request.path.substr(prefix.size());
        if (code.empty()) {
            notFound("no account given");
        }
        return respond(200, accountByCode(service_, domain::AccountCode(code)));
    }
    if (n >= 2 && n <= 4 && segments[0] == "v1" && segments[1] == "entries") {
        if (n == 2) {
            if (request.method == "GET") {
                return listEntries(service_, request);
            }
            if (request.method == "POST") {
                noQuery(request);
                return postEntry(service_, request);
            }
            methodNotAllowed("GET, POST");
        }
        const ledger::PostingId id = entryId(segments[2]);
        noQuery(request);
        if (n == 3) {
            requireMethod(request, "GET");
            return respond(200, entryById(service_, id));
        }
        if (segments[3] == "reversal") {
            requireMethod(request, "POST");
            return reverseEntry(service_, request, id);
        }
    }
    if (n == 2 && segments[0] == "v1" && segments[1] == "trial-balance") {
        requireMethod(request, "GET");
        return trialBalance(service_, request);
    }
    notFound("no such endpoint: " + request.path);
}

} // namespace ledgercore::server
