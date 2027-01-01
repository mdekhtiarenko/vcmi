/*
 * MCTSTreeReuseTest.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * MCTSBattleAI keeps its tree between decisions of a battle (VCMI_MCTS_REUSE): the next decision follows the actions
 * seen since from the old root and goes on from the node they lead to, under "expandall" and "pw".
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#ifdef ENABLE_MCTS_AI

#include "../server/battles/BattleTestFixture.h"
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/callback/GameRandomizer.h"
#include "lib/battle/BattleAction.h"
#include "lib/networkPacks/PacksForServer.h"
#include "server/CGameHandler.h"
#include "server/activities/ActivityProcessor.h"
#include "server/activities/BattleActivities.h"

namespace
{

/// Keeps the last action the AI sent
class ActionCapture : public IClient
{
public:
	std::optional<BattleAction> lastAction;

	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer & request, PlayerColor, bool) override
	{
		if(const auto * ma = dynamic_cast<const MakeAction *>(&request))
			lastAction = ma->ba;
		return 0;
	}
};

}

class MCTSTreeReuseTest : public BattleTestFixture
{
public:
	ActionCapture client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CMCTSBattleAI> ai;
	const CStack * griffin = nullptr;
	const CStack * pikemenNorth = nullptr;
	const CStack * pikemenSouth = nullptr;

	/// Our griffins against two units of pikemen, too far apart to fight in the first round; the griffins act first
	void setUpBattle(bool reuse, CMCTSBattleAI::Settings::Selection selection = CMCTSBattleAI::Settings::Selection::EXPAND_ALL)
	{
		startGame();
		gameHandler->randomizer->setSeed(1);
		startBattle();
		battle()->stacks.clear();
		griffin = addStack(BattleSide::ATTACKER, creatureByName("core:griffin"), BattleHex(1, 5), 8);
		pikemenNorth = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 3), 25);
		pikemenSouth = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 8), 25);

		CMCTSBattleAI::Settings settings;
		settings.iterations = 3000;
		settings.maxMs = 60000;
		settings.rolloutRounds = 1;
		settings.reuseTree = reuse;
		settings.selection = selection;
		// the old reduced set keeps the tree narrow enough that 3000 iterations reach the enemy's replies; with every
		// action (VCMI_MCTS_ACTIONS all) the griffins alone have dozens of moves and the replies are rarely expanded
		settings.actionSet = CMCTSBattleAI::Settings::ActionSet::REDUCED;
		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = std::make_shared<CMCTSBattleAI>(settings);
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
		beginCombat();
	}

	/// The server applies the action, and the AI sees it, as a client passes it on
	void play(const BattleAction & action)
	{
		ASSERT_TRUE(act(action)) << action.toString();
		ai->actionFinished(BattleID(0), action);
	}

	void decide()
	{
		ASSERT_EQ(battle()->battleActiveUnit()->unitId(), griffin->unitId());
		client.lastAction.reset();
		ai->activeStack(BattleID(0), griffin);
		ASSERT_TRUE(client.lastAction.has_value());
		play(*client.lastAction);
	}

	/// The enemy units that act before the griffins' next turn defend
	void defendUntilGriffin()
	{
		for(int i = 0; i < 4 && battle()->battleActiveUnit()->unitId() != griffin->unitId(); ++i)
			play(BattleAction::makeDefend(battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId())));
	}

	/// The enemy units that act before the griffins' next turn play the last decision's principal line, the replies the
	/// search tried most, so that its branch has visits to keep. A scripted reply such as defend may be tried only a few
	/// times, and the next unit's reply under it may have no child.
	void followLineUntilGriffin()
	{
		const auto & line = ai->decisions.back().principalLine;
		for(size_t step = 1; step <= 4 && battle()->battleActiveUnit()->unitId() != griffin->unitId(); ++step)
		{
			ASSERT_LT(step, line.size());
			const CStack * pikemen = battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId());
			ASSERT_EQ(line[step].unitId, pikemen->unitId()) << line[step].toString();
			play(ai->toBattleAction(BattleID(0), pikemen, line[step]));
		}
	}

	/// The griffins act and both units of pikemen play the principal line until the griffins act again
	void playRound()
	{
		decide();
		followLineUntilGriffin();
	}
};

TEST_F(MCTSTreeReuseTest, NextDecisionGoesOnFromTheBranchThatHappened)
{
	setUpBattle(true);
	playRound();
	ASSERT_EQ(ai->decisions.size(), 1);
	EXPECT_EQ(ai->decisions[0].reusedVisits, 0);

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	EXPECT_GT(ai->decisions[1].reusedVisits, 0);
	// the kept node is below the griffins' chosen action, not the old root
	EXPECT_LE(ai->decisions[1].reusedVisits, ai->decisions[0].chosenVisits);
	// the budget of the decision comes on top of what was kept
	EXPECT_EQ(ai->decisions[1].iterations, 3000);
}

/// Under "pw" the kept root's visits count in k(n): the root of the next decision starts with them
TEST_F(MCTSTreeReuseTest, WideningGoesOnFromTheBranchThatHappened)
{
	setUpBattle(true, CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING);
	playRound();
	ASSERT_EQ(ai->decisions.size(), 1);
	EXPECT_EQ(ai->decisions[0].reusedVisits, 0);

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	const auto & second = ai->decisions[1];
	EXPECT_GT(second.reusedVisits, 0);
	EXPECT_EQ(second.iterations, 3000);
	const CMCTSBattleAI::Settings defaults;
	const double visits = second.reusedVisits + second.iterations;
	EXPECT_EQ(second.widenK, static_cast<int>(std::ceil(defaults.widenC * std::pow(visits + 1.0, defaults.widenAlpha))));
}

TEST_F(MCTSTreeReuseTest, ActionOutsideTheTreeStartsAnEmptyTree)
{
	setUpBattle(true);
	decide();
	// a step away from the griffins is none of the moves the search tries with the reduced set (one move towards each
	// enemy out of reach)
	const CStack * pikemen = battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId());
	ASSERT_EQ(pikemen->unitSide(), BattleSide::DEFENDER);
	const BattleHex away(15, pikemen == pikemenNorth ? 1 : 10);
	play(BattleAction::makeMove(pikemen, away));
	defendUntilGriffin();

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	EXPECT_EQ(ai->decisions[1].reusedVisits, 0);
}

TEST_F(MCTSTreeReuseTest, NewBattleStartsAnEmptyTree)
{
	setUpBattle(true);
	playRound();
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	EXPECT_EQ(ai->decisions[1].reusedVisits, 0);
}

TEST_F(MCTSTreeReuseTest, OffKeepsNoTree)
{
	setUpBattle(false);
	playRound();

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	EXPECT_EQ(ai->decisions[1].reusedVisits, 0);
}

#endif
