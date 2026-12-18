# Accounting model

The accounting rules LedgerCore enforces: double entry, sign conventions, closing, periods, and computed accounts.

## Model

Each `AccountType` has a normal balance side — the side on which activity increases that account's balance:

| Account Type | Normal Balance | Increases On |
|---|---|---|
| Asset | Debit | Debit |
| Expense | Debit | Debit |
| Liability | Credit | Credit |
| Equity | Credit | Credit |
| Revenue | Credit | Credit |

In short: **Asset / Expense accounts are debit-positive; Liability / Equity / Revenue accounts are credit-positive.**

`Ledger` stores exactly one signed `Money` balance per `AccountId`, expressed under this normal-balance convention (`domain::signedEffect`) — not as a raw debit-minus-credit total. Because different accounts can have opposite normal-balance polarity, the raw signed balances stored in the `Ledger` do **not** sum to zero across all accounts; a balanced journal entry does not imply a zero-sum of stored `Ledger` balances.

What *is* guaranteed is the Trial Balance invariant: `TrialBalance` converts each account's signed `Ledger` balance back into a debit/credit presentation (`domain::debitCreditPresentation`, the exact inverse of `signedEffect`), and every `TrialBalance` generated from a correctly-posted `Ledger` satisfies:

```
totalDebits == totalCredits
```

This single conversion pair (`isDebitNormal` / `signedEffect` / `debitCreditPresentation`, all in `domain::NormalBalance`) is the one place the sign convention is defined; `posting`, `trialbalance`, `reporting`, and `closing` all reuse it rather than re-deriving it.

### Closing Entries and Retained Earnings

`closing::closeTemporaryAccounts(chart, ledger, retainedEarnings, cutoff)` closes all Revenue and Expense activity dated **strictly before `cutoff`** — exactly the balances `TrialBalance::generateAsOf(cutoff)` shows — into `retainedEarnings`, which must be a leaf Equity account. It posts one balanced `JournalEntryKind::Closing` entry through `posting::post`:

- each Revenue/Expense account with a non-zero balance gets one line on the opposite column of its trial-balance presentation (a credit balance is debited, a debit balance is credited), bringing it to zero;
- retained earnings gets the difference: a **credit** for net income, a **debit** for net loss (no line if revenue and expenses offset exactly).

```
Sales 700 Cr, Rent 250 Dr  ──close──►  Dr Sales 700 · Cr Rent 250 · Cr Retained Earnings 450
```

The closing entry is dated one microsecond before `cutoff` (`domain::kClosingCutoffOffset` — exactly representable on every supported platform, so the same close is persisted identically everywhere), so afterwards `generateAsOf(cutoff)` is a post-closing trial balance (temporary accounts zero, retained earnings holding the result), while anything dated at or after `cutoff` belongs to the next period.

- **Reports.** Trial balances and balance sheets include closing entries (post-closing view). Income statements exclude them (`trialbalance::ClosingEntries::Exclude`), so a closed year's income statement still reports its revenue, expenses, and net income.
- **Repeated closing.** A second close with the same cutoff finds every temporary balance already zero and throws `NothingToCloseException`; nothing is posted. If backdated activity is posted into an already-closed range, closing that cutoff again closes exactly the residual — unless the range has also been *locked* as a closed accounting period ([§7](#accounting-periods-and-period-locking)), in which case such backdated postings are rejected in the first place.
- **Guard rail.** Because income statements exclude closing entries, `posting::post` accepts a closing-kind entry only if it is exactly a complete close: Revenue/Expense/Equity accounts only, each account at most once, at most one Equity destination, and every Revenue/Expense balance brought to zero as of the entry's cutoff (its date + 1µs). Partial, reversed, split, or padded "closing" entries are rejected — whether posted live or replayed from a hand-edited snapshot — so the marker can never hide or reshape ordinary activity.

## Period semantics

`Period` is a validated, half-open range: `[start, end)`.

```
April 2026:  [2026-04-01T00:00:00Z, 2026-05-01T00:00:00Z)
```

- `start` is included; `end` is excluded.
- Adjacent periods tile a timeline without overlap or gap — one period's `end` is the next period's `start`, and that shared instant belongs to the later period only.
- Filtering is based on a `JournalEntry`'s business `date()`, never its posting order — entries are not assumed to be posted in date order.
- A whole `JournalEntry` is included or excluded as a single unit; its lines are never split across a period boundary.

This produces two distinct report shapes:

- **`TrialBalance::generateAsOf(cutoff)`** — "as of" a single instant: includes every entry whose business date is strictly before `cutoff`.
- **`TrialBalance::generateForPeriod(period)`** — "for" a period: includes every entry whose business date falls inside `[period.start(), period.end())`.

`TrialBalance::generate(...)` (the original, cumulative form) is unchanged by this: it still reflects the Ledger's full running balance, with no date filtering at all.

### Accounting Periods and Period Locking

An accounting period is a `domain::Period` — the same `[start, end)` business-date range `generateForPeriod` uses — registered on a `Ledger` with a state:

```
ledger.defineAccountingPeriod(Period(2027-01-01, 2028-01-01));   // Open
ledger.closeAccountingPeriod(Period(2027-01-01, 2028-01-01));    // Open -> Closed
```

- **Identity and shape.** A period is identified by its exact `[start, end)` bounds. Periods may not overlap (or duplicate), so no date ever belongs to two periods; adjacent periods and gaps are allowed, and periods may be defined in any order (they are kept, listed, and persisted in start order).
- **Lifecycle.** `Open → Closed`, one way. Closing an undefined period or closing twice is rejected. **Reopening is not supported**: there is no API for it, and redefining a closed range is rejected as an overlap.
- **What a closed period prevents.** `posting::post` rejects (`ClosedPeriodPostingException`) every entry — standard or closing — whose business date lies inside a closed period, before any Ledger mutation; the message names the posting date and the period. An entry dated exactly at the period's `end` belongs to the next period and is accepted. Open periods and dates outside every period are unrestricted.
- **What it does not do.** A lock is metadata about future postings only. It never changes a balance, a posted entry, a trial balance, a balance sheet, or an income statement — locking is not a reporting filter.

**Closing entries and period locking are separate operations.** *Closing entries transfer temporary-account balances* into retained earnings; *closing a period prevents subsequent postings into that period*. Neither implies the other:

- A period can be locked without a closing entry — e.g. lock months as they finish and close Revenue/Expense only at year end. The temporary balances simply stay open until a later close.
- A closing entry for cutoff `C` is dated `C − 1µs`, inside the period ending at `C`, so it must be posted **before** that period is locked. The supported year-end workflow is therefore: `close` the year, *then* lock the year's last period. Closing into an already-locked period is rejected like any other posting into it.

Snapshots persist each period's bounds and **current** state (format `v3`) — final-state semantics, not an audit log: a snapshot does not record *when* a period was closed, so it cannot tell whether a historical entry was posted before or after the close (live, only "before" is possible). Loading replays the whole journal first and then restores the periods, wherever their records appear in the file, so entries dated inside a closed period load as legitimate history, and the restored lock rejects any *new* posting dated inside it.

### Journal History Queries

`journalquery` is a read-only projection of `ledger.postedEntries()` — no second store, index, or cache:

```cpp
const auto entries = journalquery::findJournalEntries(
    ledger, JournalQuery()
                .withDateRange(Period(start, end))        // business date in [start, end)
                .withAccount(cashId)                      // on any debit or credit line
                .withKind(EntryKindFilter::StandardOnly)); // or ClosingOnly / All (default)
```

- **Filters** combine with AND; an unset filter matches everything. Entry kind comes only from `JournalEntry::kind()`, never from descriptions or line shapes.
- **Historical, not lock-aware.** A date-range query returns the same entries whether or not an accounting period covering those dates is open or closed — period locking restricts *postings*, never history.
- **Ordering.** Results are in the Ledger's posting order (ascending `PostingId`), the journal's only stable order. They are *not* re-sorted by business date: a backdated entry appears where it was posted, and entries sharing a date keep their posting order. Lines appear in their recorded order.
- **Results** are copies of the matching `PostedJournalEntry`s (posting id, business date, description, kind, currency, lines), so they stay valid after later postings. Cost is a linear scan: O(entries × lines per entry).
- **Persistence.** Queries operate on journal history only, so they return identical results before saving and after loading any v1/v2/v3 snapshot.

## Formulas and computed accounts

A computed account is a name bound to a formula string, registered with `ComputedAccountRegistry::define`:

```cpp
registry.define(ComputedAccountName("GrossProfit"), "#4000 - #5000");
```

`#4000` and `#5000` are real Chart-of-Accounts references (resolved via a caller-supplied `AccountResolver`, typically backed by a `ChartOfAccounts` + `Ledger` pair). Once defined, `GrossProfit` can be referenced from another formula with `@GrossProfit`:

```cpp
registry.define(ComputedAccountName("DoubleGrossProfit"), "@GrossProfit * 2");
```

Evaluating `DoubleGrossProfit` recursively resolves `@GrossProfit`, which resolves `#4000` and `#5000` against the real ledger — with cycle detection across the whole dependency graph, and no mutation of the underlying `Ledger` at any point.

`#code` resolves to the account's normal-balance-signed Ledger balance (so `#4000 - #5000` is revenue minus expenses), and only leaf accounts can be referenced.

Reference grammar: after `#` (account) or `@` (computed account), a reference extends over every following letter, digit, `.`, `_`, or `-`. Hyphens and dots are deliberately valid code characters (codes like `1000-01` or `1000.10` are common numbering styles), so subtraction directly after a reference must be separated from it:

| Formula | Meaning |
|---|---|
| `#1000-1` | account `1000-1` |
| `#1000 - 1` or `(#1000)-1` | account `1000` minus 1 |
| `#1000 - #2000` | account `1000` minus account `2000` |
| `#1000-#2000` | syntax error (reference `1000-` followed by `#2000`) |
| `#1000+#2000` | account `1000` plus account `2000` |

The two responsibilities are kept distinct:

```
Formula Engine   → parses and evaluates one expression string into a Money/Rational result
Computed Accounts → names formulas, resolves @name references against each other,
                     detects dependency cycles, and drives evaluation
```

The Formula Engine has no knowledge of `ComputedAccountRegistry`, `ChartOfAccounts`, or `Ledger` — it only knows `AccountResolver` and `ComputedAccountResolver`, two narrow abstractions supplied by the caller.

### Resource Limits and Complexity

The engine bounds every recursion and every super-linear cost that input can drive, so a malformed or adversarial snapshot, formula, or script is rejected with an ordinary LedgerCore error instead of overflowing the stack or hanging:

| Limit | Value | Bounds | On violation |
|---|---|---|---|
| `ChartOfAccounts::kMaxDepth` | 1000 levels | account-tree depth (checked when a child is attached, live or on load) | `ChartDepthExceededException` |
| `formula::kMaxFormulaDepth` | 128 levels | a formula's syntax-tree depth and parenthesis/unary nesting | `FormulaSyntaxException` |
| `ComputedAccountRegistry::kMaxEvaluationDepth` | 256 levels | the summed formula depth along a chain of nested `@name` references | `ComputedAccountDepthExceededException` |
| `posting::kMaxClosingEntries` | 1000 closing entries | closing entries one Ledger may hold (each one's validation replays history) | `ClosingEntryLimitExceededException` |

Tree traversals (trial balance, saving, account listings) and chart teardown are iterative. The formula limits were sized by measuring worst-case stack use, including under AddressSanitizer.

Costs worth knowing: posting, `hasPostingHistory`, and cumulative trial balances are O(1)/O(accounts) per call; as-of/period trial balances, journal queries, and closing are linear scans of history. Validating a closing entry replays history (O(history)), so a ledger with many closing entries pays O(closings × history) when posting them and again on load — about 1.2 s / 0.5 s for 1,000 closings over 100,000 entries. The closing-entry cap keeps that bounded: a snapshot can force at most 1,000 history replays, so load time stays proportional to file size instead of growing quadratically. All limits are LedgerCore errors, so the CLI reports them with exit code `2`.

These limits bound recursion depth and time, **not total memory**: input size itself is not capped, so a sufficiently large snapshot or script can still exhaust available memory. Typically that surfaces as `std::bad_alloc` (CLI exit code `3`), and posting, closing, adding accounts, and defining computed accounts are all-or-nothing under allocation failure; on a system that overcommits memory, the operating system may terminate the process instead.
