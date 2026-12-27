/*
 * MCTSStateValueTest.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * How MCTSBattleAI scores a search state: one formula for every state, 0.5 + 0.5 * (own share - enemy share),
 * whether the battle is over or not, and 0 for a draw.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#ifdef ENABLE_MCTS_AI
#include "AI/MCTSBattleAI/MCTSBattleAI.h"

namespace
{
constexpr BattleSide US = BattleSide::ATTACKER;
constexpr BattleSide THEM = BattleSide::DEFENDER;

double value(std::optional<BattleSide> winner, double own, double enemy)
{
	return CMCTSBattleAI::stateValue(winner, US, own, enemy);
}
}

TEST(MCTSStateValueTest, UnfinishedBattleUsesShareDifference)
{
	EXPECT_DOUBLE_EQ(value(std::nullopt, 1.0, 1.0), 0.5);
	EXPECT_DOUBLE_EQ(value(std::nullopt, 0.9, 0.5), 0.7);
	EXPECT_DOUBLE_EQ(value(std::nullopt, 0.2, 0.8), 0.2);
}

TEST(MCTSStateValueTest, WinDependsOnWhatIsLeft)
{
	EXPECT_DOUBLE_EQ(value(US, 1.0, 0.0), 1.0);
	EXPECT_DOUBLE_EQ(value(US, 0.05, 0.0), 0.525);
	// summoned enemy units still standing after the win don't count
	EXPECT_DOUBLE_EQ(value(US, 0.5, 0.1), 0.75);
}

TEST(MCTSStateValueTest, CostlyWinScoresBelowCheapUnfinishedFight)
{
	EXPECT_LT(value(US, 0.05, 0.0), value(std::nullopt, 0.9, 0.5));
}

TEST(MCTSStateValueTest, LossUsesTheSameFormula)
{
	EXPECT_DOUBLE_EQ(value(THEM, 0.0, 0.4), 0.3);
	EXPECT_DOUBLE_EQ(value(THEM, 0.2, 1.0), 0.0); // our summoned units left after the loss don't count
}

TEST(MCTSStateValueTest, DrawIsZero)
{
	EXPECT_DOUBLE_EQ(value(BattleSide::NONE, 0.0, 0.0), 0.0);
}

TEST(MCTSStateValueTest, ValueStaysInRange)
{
	// our side can grow above its start with summoned units
	EXPECT_DOUBLE_EQ(value(std::nullopt, 1.5, 0.0), 1.0);
	EXPECT_DOUBLE_EQ(value(std::nullopt, 0.0, 1.5), 0.0);
}
#endif
