# Command-line interface

`ledgercore`: an interactive REPL, a script runner, and a client for crash-safe data directories.

## Running the CLI

The executable is built at `build/src/cli/ledgercore` (with Visual Studio generators, `build\src\cli\<config>\ledgercore.exe`). A new session uses USD; a loaded snapshot keeps the currency it was saved with.

```sh
build/src/cli/ledgercore                    # interactive REPL, in memory
build/src/cli/ledgercore --script session.txt
build/src/cli/ledgercore --data-dir books   # REPL; every change saved to books/ as it is made
build/src/cli/ledgercore --data-dir books --script session.txt
build/src/cli/ledgercore --version          # prints the version, e.g. 1.2.1, and exits 0
```

`--version` prints only the version number — the CMake `project()` version, the same one the installed package reports — and exits without starting a session. Any other argument combination prints `usage: ledgercore [--data-dir <dir>] [--script <path>] | --version` and exits with code `1`.

With `--data-dir`, a missing or empty directory is created as a new ledger (in USD); a directory holding anything else is refused and left untouched, as is one another `ledgercore` process has open. A session in a data directory looks like this — killing the process at any point loses nothing it reported as done:

```
$ ledgercore --data-dir books
LedgerCore CLI -- data directory books; every change is saved as it is made.
Recovered change 41 (6 replayed from the log after the snapshot of change 35).
ledgercore> post --date 2026-03-01 --description Sale --debit 1000:12.50 --credit 4000:12.50
posted entry #39
ledgercore> checkpoint
checkpoint: snapshot of change 42 written, log restarted
```

A client that may retry gives each post an idempotency key; corrections are reversals, never edits:

```
ledgercore> post --date 2026-03-02 --description "Order 1001" --debit 1000:80.00 --credit 4000:80.00 --key order-1001
posted entry #40
ledgercore> post --date 2026-03-02 --description "Order 1001" --debit 1000:80.00 --credit 4000:80.00 --key order-1001
entry #40 was already posted with key 'order-1001'; nothing changed
ledgercore> reverse 40 --date 2026-03-05 --description "Order 1001 cancelled" --key cancel-1001
posted entry #41, reversing entry #40
ledgercore> journal --from 2026-03-02 --to 2026-03-06
Journal (USD): 2 entries
#40  2026-03-02  standard  "Order 1001"  key order-1001  reversed by #41
  DEBIT   1000      Cash                             80.00 USD
  CREDIT  4000      Sales                            80.00 USD
#41  2026-03-05  standard  "Order 1001 cancelled"  key cancel-1001  reverses #40
  CREDIT  1000      Cash                             80.00 USD
  DEBIT   4000      Sales                            80.00 USD
```

Example script:

```
account create-root --code 1000 --name Cash --type asset
account create-root --code 4000 --name Sales --type revenue
post --date 2026-04-15 --description "Sold widgets" --debit 1000:250.00 --credit 4000:250.00
trial-balance
balance-sheet --as-of 2026-05-01
income-statement --from 2026-04-01 --to 2026-05-01
computed define --name GrossProfit --formula "#4000"
save books.snapshot
```

Closing a year into retained earnings (account `3100`, an Equity account) — all Revenue/Expense activity before 2027-01-01 — and then locking that year against further postings (`--end` is exclusive):

```
period create --start 2026-01-01 --end 2027-01-01
close --retained-earnings 3100 --as-of 2027-01-01
period close --start 2026-01-01 --end 2027-01-01
period list
```

Querying journal history (`--from`/`--to` together, `--to` exclusive; `--standard` and `--closing` are mutually exclusive; filters combine):

```
journal
journal --from 2026-01-01 --to 2027-01-01
journal --account 4000 --standard
journal --closing
```

```
Journal (USD): 1 entry
#3  2026-12-31T23:59:59.999999000Z  closing  "Closing entry"
  DEBIT   4000      Sales                           700.00 USD
  CREDIT  5000      Rent                            250.00 USD
  CREDIT  3100      RetainedEarnings                450.00 USD
```

In the REPL, a failing command prints `error: ...` and the session continues. In `--script` mode the first failing command stops the run with exit code `1` (command syntax, a malformed date or amount, a date outside the supported range, or a snapshot file problem) or `2` (a rule enforced by the engine, e.g. an unbalanced entry, an unknown account, or posting to a group account); `3` means an unexpected internal error. A script that completes exits `0`.

## Command reference

Dates are `YYYY-MM-DD`. Amounts are decimals (`12.50`). Ranges include
`--from` and exclude `--to`. `--as-of D` covers everything dated
strictly before `D`.

**Accounts**

| Command | What it does |
|---|---|
| `account create-root --code C --name N --type T` | A top-level account. `T` is `asset`, `liability`, `equity`, `revenue`, or `expense` |
| `account create-child --parent P --code C --name N` | An account under `P`. It takes its parent's type, and `P` becomes a group account |
| `account list [--tree]` | Every account, in code order, or as a tree |
| `account show C` | One account: its type, whether it is a group or a leaf, and its parent |

**Postings**

| Command | What it does |
|---|---|
| `post --date D --description T --debit C:A --credit C:A [--key K]` | Posts a balanced entry. Repeat `--debit` / `--credit` for more lines. With `--key`, a retry of the same request is answered without posting twice |
| `reverse N --date D [--description T] [--key K]` | Posts the exact mirror of entry `N`. An entry can be reversed once |

**Reports**

| Command | What it does |
|---|---|
| `trial-balance [--as-of D \| --from D --to D]` | Debits and credits per account: cumulative, as of a date, or for a range |
| `balance-sheet [--as-of D]` | Assets, liabilities, equity, and unclosed net income |
| `income-statement [--from D --to D]` | Revenue, expenses, and net income |
| `journal [--from D --to D] [--account C] [--standard \| --closing]` | Posted entries, with their keys and reversal links |

**Formulas and computed accounts**

| Command | What it does |
|---|---|
| `formula eval "EXPR"` | Evaluates a formula once. `#4000` is account 4000's balance, and `@Name` is a computed account's value |
| `computed define --name N --formula "EXPR"` | A named formula. It can refer to computed accounts defined later; a cycle is reported, with its path, when evaluated |
| `computed list` | Every computed account and its formula |
| `computed eval N` | Evaluates a computed account |

**Closing and periods**

| Command | What it does |
|---|---|
| `close --retained-earnings C --as-of D` | Closes revenue and expense dated before `D` into equity account `C` |
| `period create --start D --end D` | Defines an accounting period |
| `period close --start D --end D` | Locks the period: postings dated inside it are rejected |
| `period list` | Every period and whether it is open or closed |

**Session**

| Command | What it does |
|---|---|
| `save PATH`, `load PATH` | Writes or reads a snapshot file. `load` is refused with `--data-dir`, since the directory is the ledger |
| `checkpoint` | With `--data-dir`: writes a snapshot and starts an empty log |
| `exit`, `quit` | Ends the session (so does end of input) |

## Demo walkthrough

[`examples/demo.txt`](../examples/demo.txt) is a 27-command script that exercises the whole system: a chart with a group account, a fiscal year, three postings, a trial balance and income statement, two computed accounts (one referencing the other), a journal query, a year-end close into retained earnings, a period lock, a post-closing balance sheet, and a save → load → save round trip. A CTest case runs it on every build, so it stays in sync with the CLI.

```sh
cmake -S . -B build && cmake --build build
cd build                       # the demo writes its two snapshots here (ignored by git)
src/cli/ledgercore --script ../examples/demo.txt
cmp demo.snapshot demo-reloaded.snapshot && echo "reloaded session saves identically"
```

What to look for in the output:

- **Income statement:** Sales 700.00, Rent 250.00, Net Income 450.00.
- **Computed accounts:** `EstimatedTax` = `@NetIncome * 0.3` = `135.00 USD`, evaluated with exact rational arithmetic.
- **Closing:** `posted closing entry #4 into 3100 as of 2027-01-01 (net income 450.00 USD)`; `journal --closing` shows it dated `2026-12-31T23:59:59.999999000Z` (one microsecond before the cutoff), with Sales and Rent brought to zero.
- **Balance sheet:** Assets 700.00 = Liabilities 250.00 + Retained Earnings 450.00, unclosed net income 0.00.
- **Reload:** the trial balance after `load` matches the one before `save`, and `cmp` finds the two snapshots byte-identical. The snapshot itself (`demo.snapshot`) is plain text and worth reading: chart, `ENTRY`/`CLOSING` records in exact minor units, the `PERIOD` lock, and the computed definitions.

To see the period lock reject a backdated posting while later dates are still accepted, continue interactively from the saved snapshot:

```sh
printf '%s\n' 'load demo.snapshot' \
  'post --date 2026-12-15 --description "Late sale" --debit 1010:10.00 --credit 4000:10.00' \
  'post --date 2027-01-05 --description "New year sale" --debit 1010:10.00 --credit 4000:10.00' \
  | src/cli/ledgercore
# output includes:
# error: Cannot post an entry dated 2026-12-15 into closed accounting period [2026-01-01, 2027-01-01)
# posted entry #5
```
