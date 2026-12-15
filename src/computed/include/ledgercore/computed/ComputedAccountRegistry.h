#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ledgercore/computed/ComputedAccountDefinition.h"
#include "ledgercore/domain/Money.h"
#include "ledgercore/formula/AccountResolver.h"
#include "ledgercore/formula/ComputedAccountName.h"

namespace ledgercore::computed {

// A mutable, incrementally-built collection of computed-account
// definitions -- the sole source of truth for `@name` references.
// Mirrors ChartOfAccounts's shape (a growing collection of named
// definitions, built up over configuration time) rather than
// TrialBalance's (a fresh snapshot regenerated on every read):
// computed-account definitions change rarely, closer to chart
// configuration than to a Ledger balance.
//
// Not copyable: like ChartOfAccounts, this has identity.
class ComputedAccountRegistry {
public:
    // The evaluation budget: while resolving nested @name references, the
    // sum of the syntax-tree depths (formula::syntaxTreeDepth) of every
    // definition currently being evaluated may not exceed this. It is an
    // upper bound on the formula evaluator's recursion across the whole
    // dependency chain, so a pathological set of definitions -- e.g. from a
    // hand-made snapshot, whether one very deep chain or many nested
    // formulas -- fails with ComputedAccountDepthExceededException instead
    // of exhausting the stack. Any single formula (at most
    // formula::kMaxFormulaDepth deep) always fits.
    static constexpr std::size_t kMaxEvaluationDepth = 256;

    ComputedAccountRegistry() = default;

    ComputedAccountRegistry(const ComputedAccountRegistry&) = delete;
    ComputedAccountRegistry& operator=(const ComputedAccountRegistry&) = delete;

    // Parses formulaSource once (via ComputedAccountDefinition's
    // constructor) and stores the definition. Throws
    // ComputedAccountAlreadyDefinedException if name is already defined,
    // or formula::FormulaSyntaxException if formulaSource does not
    // parse.
    const ComputedAccountDefinition& define(formula::ComputedAccountName name, std::string formulaSource);

    // Throws exactly what define(name, formulaSource) would, and changes
    // nothing: once it returns, that call can fail only for lack of
    // memory. For callers that must act between validating a definition
    // and storing it (e.g. record it in a write-ahead log first). Parses
    // formulaSource, as define() does.
    void checkCanDefine(const formula::ComputedAccountName& name, const std::string& formulaSource) const;

    const ComputedAccountDefinition* find(const formula::ComputedAccountName& name) const;

    // Insertion order.
    std::vector<const ComputedAccountDefinition*> definitions() const;

    // Evaluates name's formula against realResolver for every #code
    // reference, recursively resolving @name references against this
    // registry's own definitions, with cycle detection. Each computed
    // account is evaluated at most once per call (shared dependencies are
    // memoized for the duration of the call only), so diamond-shaped
    // dependency graphs cost linear, not exponential, time. Throws
    // ComputedAccountDepthExceededException if nested references exceed
    // kMaxEvaluationDepth, and
    // UnknownComputedAccountException if name (or any @name it
    // transitively depends on) is not defined, FormulaCycleException on
    // a dependency cycle, FormulaEvaluationException if the formula's
    // result is not a Money value, or whatever formula::evaluate() /
    // realResolver otherwise throws (e.g. UnknownAccountReferenceException,
    // domain::CurrencyMismatchException, domain::MoneyOverflowException).
    domain::Money evaluate(const formula::ComputedAccountName& name, const formula::AccountResolver& realResolver) const;

private:
    void ensureNotDefined(const formula::ComputedAccountName& name) const;

    std::unordered_map<std::string, std::unique_ptr<ComputedAccountDefinition>> definitionsByName_;
    std::vector<std::string> insertionOrder_;
};

} // namespace ledgercore::computed
