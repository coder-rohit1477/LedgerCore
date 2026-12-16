#include "CommandParser.h"

#include <gtest/gtest.h>

#include <random>
#include <string>

namespace {

using ledgercore::cli::CliUsageError;
using ledgercore::cli::CommandKind;
using ledgercore::cli::ParsedCommand;
using ledgercore::cli::parseLine;

TEST(CommandParserTest, ValidAccountCreateRootCommand) {
    const std::optional<ParsedCommand> pc = parseLine("account create-root --code 1000 --name Cash --type asset");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::AccountCreateRoot);
    EXPECT_EQ(pc->code, "1000");
    EXPECT_EQ(pc->name, "Cash");
    EXPECT_EQ(pc->type, "asset");
}

TEST(CommandParserTest, ValidAccountCreateChildCommand) {
    const std::optional<ParsedCommand> pc =
        parseLine("account create-child --parent 1000 --code 1010 --name \"Petty Cash\"");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::AccountCreateChild);
    EXPECT_EQ(pc->parentCode, "1000");
    EXPECT_EQ(pc->code, "1010");
    EXPECT_EQ(pc->name, "Petty Cash");
}

TEST(CommandParserTest, ValidAccountListWithTreeFlag) {
    const std::optional<ParsedCommand> pc = parseLine("account list --tree");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::AccountList);
    EXPECT_TRUE(pc->tree);
}

TEST(CommandParserTest, ValidAccountListWithoutTreeFlag) {
    const std::optional<ParsedCommand> pc = parseLine("account list");
    ASSERT_TRUE(pc.has_value());
    EXPECT_FALSE(pc->tree);
}

TEST(CommandParserTest, ValidAccountShowCommand) {
    const std::optional<ParsedCommand> pc = parseLine("account show 1000");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::AccountShow);
    EXPECT_EQ(pc->code, "1000");
}

TEST(CommandParserTest, ValidPostCommandWithMultipleLines) {
    const std::optional<ParsedCommand> pc = parseLine(
        "post --date 2026-04-15 --description \"Sold widgets\" --debit 1000:250.00 --credit 4000:200.00 --credit "
        "4100:50.00");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::Post);
    EXPECT_EQ(pc->date, "2026-04-15");
    EXPECT_EQ(pc->description, "Sold widgets");
    ASSERT_EQ(pc->lines.size(), 3u);
    EXPECT_EQ(pc->lines[0].accountCode, "1000");
    EXPECT_EQ(pc->lines[0].amountText, "250.00");
    EXPECT_TRUE(pc->lines[0].isDebit);
    EXPECT_EQ(pc->lines[1].accountCode, "4000");
    EXPECT_FALSE(pc->lines[1].isDebit);
    EXPECT_EQ(pc->lines[2].accountCode, "4100");
    EXPECT_FALSE(pc->lines[2].isDebit);
}

TEST(CommandParserTest, MissingRequiredOptionThrows) {
    EXPECT_THROW(parseLine("account create-root --code 1000 --name Cash"), CliUsageError);
}

TEST(CommandParserTest, MissingRequiredOptionOnPostThrows) {
    EXPECT_THROW(parseLine("post --description \"no date\" --debit 1000:10.00 --credit 2000:10.00"), CliUsageError);
}

TEST(CommandParserTest, UnknownOptionThrows) {
    EXPECT_THROW(parseLine("account create-root --code 1000 --name Cash --type asset --currency USD"),
                 CliUsageError);
}

TEST(CommandParserTest, UnknownOptionOnBalanceSheetThrows) {
    EXPECT_THROW(parseLine("balance-sheet --from 2026-01-01 --to 2026-02-01"), CliUsageError);
}

TEST(CommandParserTest, MalformedDebitArgumentMissingColonThrows) {
    EXPECT_THROW(parseLine("post --date 2026-01-01 --description x --debit 1000 --credit 2000:10.00"),
                 CliUsageError);
}

TEST(CommandParserTest, MalformedDebitArgumentEmptyCodeThrows) {
    EXPECT_THROW(parseLine("post --date 2026-01-01 --description x --debit :10.00 --credit 2000:10.00"),
                 CliUsageError);
}

TEST(CommandParserTest, MalformedDebitArgumentEmptyAmountThrows) {
    EXPECT_THROW(parseLine("post --date 2026-01-01 --description x --debit 1000: --credit 2000:10.00"),
                 CliUsageError);
}

TEST(CommandParserTest, MutuallyExclusivePeriodFlagsOnTrialBalanceThrows) {
    EXPECT_THROW(parseLine("trial-balance --as-of 2026-01-01 --from 2026-01-01 --to 2026-02-01"), CliUsageError);
}

TEST(CommandParserTest, FromWithoutToOnTrialBalanceThrows) {
    EXPECT_THROW(parseLine("trial-balance --from 2026-01-01"), CliUsageError);
}

TEST(CommandParserTest, FromWithoutToOnIncomeStatementThrows) {
    EXPECT_THROW(parseLine("income-statement --from 2026-01-01"), CliUsageError);
}

TEST(CommandParserTest, InvalidCommandThrows) {
    EXPECT_THROW(parseLine("not-a-real-command"), CliUsageError);
}

TEST(CommandParserTest, InvalidAccountSubcommandThrows) {
    EXPECT_THROW(parseLine("account not-a-subcommand"), CliUsageError);
}

TEST(CommandParserTest, BlankLineIsSkipped) {
    EXPECT_EQ(parseLine(""), std::nullopt);
    EXPECT_EQ(parseLine("   "), std::nullopt);
}

TEST(CommandParserTest, CommentLineIsSkipped) {
    EXPECT_EQ(parseLine("# this is a comment"), std::nullopt);
}

TEST(CommandParserTest, ExitAndQuitAreRecognized) {
    const std::optional<ParsedCommand> exitCmd = parseLine("exit");
    const std::optional<ParsedCommand> quitCmd = parseLine("quit");
    ASSERT_TRUE(exitCmd.has_value());
    ASSERT_TRUE(quitCmd.has_value());
    EXPECT_EQ(exitCmd->kind, CommandKind::Exit);
    EXPECT_EQ(quitCmd->kind, CommandKind::Exit);
}

TEST(CommandParserTest, ValidTrialBalanceWithAsOf) {
    const std::optional<ParsedCommand> pc = parseLine("trial-balance --as-of 2026-05-01");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->asOf, "2026-05-01");
    EXPECT_TRUE(pc->from.empty());
}

TEST(CommandParserTest, ValidComputedDefineCommand) {
    const std::optional<ParsedCommand> pc = parseLine("computed define --name GrossProfit --formula \"#4000 - #5000\"");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::ComputedDefine);
    EXPECT_EQ(pc->computedName, "GrossProfit");
    EXPECT_EQ(pc->expression, "#4000 - #5000");
}

TEST(CommandParserTest, ValidFormulaEvalCommandJoinsUnquotedTokens) {
    const std::optional<ParsedCommand> pc = parseLine("formula eval #4000 - #5000");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::FormulaEval);
    EXPECT_EQ(pc->expression, "#4000 - #5000");
}

// ---------------------------------------------------------------------
// save / load
// ---------------------------------------------------------------------

TEST(CommandParserTest, ValidSaveCommand) {
    const std::optional<ParsedCommand> pc = parseLine("save ledger.snapshot");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::Save);
    EXPECT_EQ(pc->path, "ledger.snapshot");
}

TEST(CommandParserTest, ValidLoadCommand) {
    const std::optional<ParsedCommand> pc = parseLine("load ledger.snapshot");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::Load);
    EXPECT_EQ(pc->path, "ledger.snapshot");
}

TEST(CommandParserTest, SaveCommandSupportsQuotedPathWithSpaces) {
    const std::optional<ParsedCommand> pc = parseLine("save \"my ledger.snapshot\"");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::Save);
    EXPECT_EQ(pc->path, "my ledger.snapshot");
}

TEST(CommandParserTest, SaveWithNoPathThrows) {
    EXPECT_THROW(parseLine("save"), CliUsageError);
}

TEST(CommandParserTest, LoadWithNoPathThrows) {
    EXPECT_THROW(parseLine("load"), CliUsageError);
}

TEST(CommandParserTest, SaveWithTwoPathsThrows) {
    EXPECT_THROW(parseLine("save a b"), CliUsageError);
}

TEST(CommandParserTest, LoadWithTwoPathsThrows) {
    EXPECT_THROW(parseLine("load a b"), CliUsageError);
}

TEST(CommandParserTest, SaveWithUnknownFlagThrows) {
    EXPECT_THROW(parseLine("save --unknown ledger.snapshot"), CliUsageError);
}

TEST(CommandParserTest, LoadWithUnknownFlagThrows) {
    EXPECT_THROW(parseLine("load --unknown ledger.snapshot"), CliUsageError);
}

} // namespace

TEST(CommandParserTest, ValidCloseCommand) {
    const auto pc = parseLine("close --retained-earnings 3100 --as-of 2027-01-01");
    ASSERT_TRUE(pc.has_value());
    EXPECT_EQ(pc->kind, CommandKind::Close);
    EXPECT_EQ(pc->retainedEarningsCode, "3100");
    EXPECT_EQ(pc->asOf, "2027-01-01");
}

TEST(CommandParserTest, CloseRequiresRetainedEarningsAndAsOf) {
    EXPECT_THROW(parseLine("close --as-of 2027-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("close --retained-earnings 3100"), CliUsageError);
    EXPECT_THROW(parseLine("close"), CliUsageError);
}

TEST(CommandParserTest, CloseRejectsUnknownFlagsAndPositionals) {
    EXPECT_THROW(parseLine("close --retained-earnings 3100 --as-of 2027-01-01 --from 2026-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("close 3100 --retained-earnings 3100 --as-of 2027-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("close --retained-earnings 3100 --retained-earnings 3200 --as-of 2027-01-01"),
                 CliUsageError);
}

TEST(CommandParserTest, ValidPeriodCreateCloseAndList) {
    const auto create = parseLine("period create --start 2027-01-01 --end 2028-01-01");
    ASSERT_TRUE(create.has_value());
    EXPECT_EQ(create->kind, CommandKind::PeriodCreate);
    EXPECT_EQ(create->periodStart, "2027-01-01");
    EXPECT_EQ(create->periodEnd, "2028-01-01");

    const auto close = parseLine("period close --start 2027-01-01 --end 2028-01-01");
    ASSERT_TRUE(close.has_value());
    EXPECT_EQ(close->kind, CommandKind::PeriodClose);

    const auto list = parseLine("period list");
    ASSERT_TRUE(list.has_value());
    EXPECT_EQ(list->kind, CommandKind::PeriodList);
}

TEST(CommandParserTest, PeriodCommandsRejectMissingOrUnknownArguments) {
    EXPECT_THROW(parseLine("period"), CliUsageError);
    EXPECT_THROW(parseLine("period reopen --start 2027-01-01 --end 2028-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("period create --start 2027-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("period close --end 2028-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("period create --start 2027-01-01 --end 2028-01-01 --state closed"), CliUsageError);
    EXPECT_THROW(parseLine("period list --all"), CliUsageError);
}

TEST(CommandParserTest, ValidJournalCommands) {
    const auto all = parseLine("journal");
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(all->kind, CommandKind::Journal);
    EXPECT_TRUE(all->from.empty());
    EXPECT_TRUE(all->code.empty());
    EXPECT_FALSE(all->standardOnly);
    EXPECT_FALSE(all->closingOnly);

    const auto filtered = parseLine("journal --from 2026-01-01 --to 2027-01-01 --account 1000 --closing");
    ASSERT_TRUE(filtered.has_value());
    EXPECT_EQ(filtered->from, "2026-01-01");
    EXPECT_EQ(filtered->to, "2027-01-01");
    EXPECT_EQ(filtered->code, "1000");
    EXPECT_TRUE(filtered->closingOnly);
    EXPECT_FALSE(filtered->standardOnly);

    EXPECT_TRUE(parseLine("journal --standard")->standardOnly);
}

TEST(CommandParserTest, JournalRejectsContradictoryMissingOrUnknownArguments) {
    EXPECT_THROW(parseLine("journal --standard --closing"), CliUsageError);
    EXPECT_THROW(parseLine("journal --closing --closing"), CliUsageError);
    EXPECT_THROW(parseLine("journal --from 2026-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("journal --to 2027-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("journal --account"), CliUsageError);
    EXPECT_THROW(parseLine("journal --account 1000 --account 2000"), CliUsageError);
    EXPECT_THROW(parseLine("journal --as-of 2027-01-01"), CliUsageError);
    EXPECT_THROW(parseLine("journal --kind closing"), CliUsageError);
    EXPECT_THROW(parseLine("journal 1000"), CliUsageError);
}

TEST(CommandParserTest, PostTakesAnOptionalIdempotencyKey) {
    const auto keyed = parseLine("post --date 2026-01-01 --description Sale --debit 1000:5 --credit 4000:5 --key order-1");
    ASSERT_TRUE(keyed.has_value());
    EXPECT_EQ(keyed->kind, CommandKind::Post);
    EXPECT_EQ(keyed->idempotencyKey, "order-1");
    EXPECT_TRUE(parseLine("post --date 2026-01-01 --description Sale --debit 1000:5 --credit 4000:5")
                    ->idempotencyKey.empty());
    EXPECT_THROW(parseLine("post --date 2026-01-01 --description Sale --debit 1000:5 --credit 4000:5 --key"),
                 CliUsageError);
    EXPECT_THROW(parseLine("post --date 2026-01-01 --description Sale --debit 1000:5 --credit 4000:5 --key a --key b"),
                 CliUsageError);
}

TEST(CommandParserTest, ValidReverseCommands) {
    const auto plain = parseLine("reverse 12 --date 2026-02-01");
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(plain->kind, CommandKind::Reverse);
    EXPECT_EQ(plain->entryNumber, "12");
    EXPECT_EQ(plain->date, "2026-02-01");
    EXPECT_TRUE(plain->description.empty());
    EXPECT_TRUE(plain->idempotencyKey.empty());

    const auto full = parseLine("reverse --key refund-7 --description \"Wrong customer\" 12 --date 2026-02-01");
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(full->entryNumber, "12");
    EXPECT_EQ(full->description, "Wrong customer");
    EXPECT_EQ(full->idempotencyKey, "refund-7");
}

TEST(CommandParserTest, ReverseRejectsMissingExtraOrUnknownArguments) {
    EXPECT_THROW(parseLine("reverse"), CliUsageError);
    EXPECT_THROW(parseLine("reverse 12"), CliUsageError);                       // no --date
    EXPECT_THROW(parseLine("reverse --date 2026-02-01"), CliUsageError);         // no entry
    EXPECT_THROW(parseLine("reverse 12 13 --date 2026-02-01"), CliUsageError);   // two entries
    EXPECT_THROW(parseLine("reverse 12 --date 2026-02-01 --debit 1000:5"), CliUsageError);
    EXPECT_THROW(parseLine("reverse 12 --date 2026-02-01 --date 2026-02-02"), CliUsageError);
}

TEST(CommandParserTest, RandomCommandLinesEitherParseOrRaiseUsageErrors) {
    // Fuzz smoke for the CLI grammar: seeded random token soup built from
    // real verbs, flags, and junk. parseLine() may only succeed or throw
    // CliUsageError.
    const std::vector<std::string> pieces = {
        "account", "create-root", "create-child", "list", "show", "post", "trial-balance", "balance-sheet",
        "income-statement", "formula", "eval", "computed", "define", "close", "period", "create", "journal",
        "save", "load", "exit", "reverse", "checkpoint", "--key", "12", "--code", "--name", "--type", "--parent", "--date", "--description", "--debit",
        "--credit", "--as-of", "--from", "--to", "--formula", "--retained-earnings", "--start", "--end", "--account",
        "--standard", "--closing", "--tree", "--", "-", "\"", "\"quoted value\"", "1000:5.00", "2026-01-01", "#1000",
        "x", ":", "", "--bogus"};
    std::mt19937_64 rng(77);
    for (int iteration = 0; iteration < 5000; ++iteration) {
        std::string line;
        const std::size_t count = rng() % 9;
        for (std::size_t i = 0; i < count; ++i) {
            line += pieces[rng() % pieces.size()] + (rng() % 7 == 0 ? "" : " ");
        }
        try {
            parseLine(line);
        } catch (const CliUsageError&) {
        }
    }
    const std::string huge(200000, 'a');
    EXPECT_THROW(parseLine(huge), CliUsageError);
    EXPECT_NO_THROW(parseLine("journal " + std::string(50000, ' ')));
}
