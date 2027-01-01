/*
 * MCTSTreeReuseTest.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * MCTSBattleAI keeps its tree between decisions of a battle (VCMI_MCTS_REUSE): the next decision follows the actions
 * seen since from the old root and goes on from the node they lead to, under "expandall" and "pw", and through the
 * NO_CAST edges of the hero level (VCMI_MCTS_HERO_LEVEL).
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
		CMCTSBattleAI::Settings settings;
		settings.iterations = 3000;
		settings.maxMs = 60000;
		settings.rolloutRounds = 1;
		settings.reuseTree = reuse;
		settings.selection = selection;
		// the old reduced set keeps the tree narrow enough that 3000 iterations reach the enemy's replies; with every
		// action (VCMI_MCTS_ACTIONS all) the griffins alone have dozens of moves and the replies are rarely expanded
		settings.actionSet = CMCTSBattleAI::Settings::ActionSet::REDUCED;
		setUpBattle(settings, nullptr);
	}

	/// The same battle with these settings; with `spell`, our hero knows that spell and has the mana for it
	void setUpBattle(const CMCTSBattleAI::Settings & settings, const char * spell)
	{
		startGame();
		gameHandler->randomizer->setSeed(1);
		startBattle();
		battle()->stacks.clear();
		griffin = addStack(BattleSide::ATTACKER, creatureByName("core:griffin"), BattleHex(1, 5), 8);
		pikemenNorth = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 3), 25);
		pikemenSouth = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 8), 25);
		if(spell)
		{
			teachSpell(attackerSideHero, spellByName(spell));
			attackerSideHero->mana = 999;
		}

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

/// With the hero level the griffins' action is under the NO_CAST edge of the root, which no seen action shows: the next
/// decision follows the seen actions through it. With k(n) = 1 and nothing kept besides k, the tree is one line:
/// NO_CAST, the griffins' action, the replies, and the hero's node of the griffins' next turn. The next decision starts
/// at the node of the line the replies lead to
TEST_F(MCTSTreeReuseTest, HeroLevelGoesOnThroughNoCast)
{
	CMCTSBattleAI::Settings settings;
	settings.iterations = 60;
	settings.maxMs = 60000;
	settings.rolloutRounds = 1;
	settings.reuseTree = true;
	settings.actionSet = CMCTSBattleAI::Settings::ActionSet::REDUCED;
	settings.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	settings.widenKeep = CMCTSBattleAI::Settings::WidenKeep::NONE;
	settings.widenAlpha = 0;
	settings.widenC = 1;
	settings.heroLevel = true;
	setUpBattle(settings, "slow");

	decide();
	ASSERT_EQ(ai->decisions.size(), 1);
	const auto first = ai->decisions[0];
	EXPECT_TRUE(first.heroNode);
	EXPECT_TRUE(first.chosenUnderNoCast);
	ASSERT_GE(first.principalLine.size(), 2);
	ASSERT_EQ(first.principalLine[0].kind, MCTSAction::Kind::NO_CAST);
	EXPECT_EQ(first.principalLine[1].toString(), first.chosen);

	ASSERT_EQ(first.principalVisits.size(), first.principalLine.size());

	// the enemy units play the replies of the line, which follow the griffins' action
	size_t reached = 1;
	for(size_t step = 2; step < 6 && battle()->battleActiveUnit()->unitId() != griffin->unitId(); ++step)
	{
		ASSERT_LT(step, first.principalLine.size());
		const CStack * pikemen = battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId());
		ASSERT_EQ(first.principalLine[step].unitId, pikemen->unitId()) << first.principalLine[step].toString();
		play(ai->toBattleAction(BattleID(0), pikemen, first.principalLine[step]));
		reached = step;
	}
	ASSERT_GE(reached, 2);

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	EXPECT_TRUE(ai->decisions[1].heroNode);
	EXPECT_GT(ai->decisions[1].reusedVisits, 0);
	EXPECT_EQ(ai->decisions[1].reusedNodeVisits, first.principalVisits[reached]);
	EXPECT_LE(ai->decisions[1].reusedVisits, ai->decisions[1].reusedNodeVisits);
}

/// A hero cast keeps the griffins' turn, and the next decision, the griffins' action after the cast, goes on from the
/// cast's node with the visits of its children; the hero has cast in this round, so it has no node there. A Lightning Bolt on the
/// pikemen is clearly better than not casting, so the first decision is the cast
TEST_F(MCTSTreeReuseTest, HeroLevelGoesOnThroughACast)
{
	CMCTSBattleAI::Settings settings;
	settings.iterations = 60;
	settings.maxMs = 60000;
	settings.rolloutRounds = 1;
	settings.reuseTree = true;
	settings.actionSet = CMCTSBattleAI::Settings::ActionSet::REDUCED;
	settings.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	settings.heroLevel = true;
	setUpBattle(settings, "lightningBolt");

	decide();
	ASSERT_EQ(ai->decisions.size(), 1);
	const auto first = ai->decisions[0];
	EXPECT_TRUE(first.heroNode);
	ASSERT_FALSE(first.chosenUnderNoCast) << first.chosen;
	EXPECT_EQ(first.chosen.rfind("hero spell core:lightningBolt", 0), 0) << first.chosen;
	EXPECT_GT(first.chosenVisits, 0);

	decide();
	ASSERT_EQ(ai->decisions.size(), 2);
	const auto & second = ai->decisions[1];
	EXPECT_FALSE(second.heroNode);
	EXPECT_EQ(second.heroSpellActions, 0);
	EXPECT_EQ(second.chosen.find("hero spell"), std::string::npos) << second.chosen;
	EXPECT_EQ(second.reusedNodeVisits, first.chosenVisits);
	// the descent that added the cast's node rolled out from there and has no child under it
	EXPECT_EQ(second.reusedVisits, first.chosenVisits - 1);
}

/// Only our hero has a node of its own: once the enemy hero has been seen casting Slow, an enemy unit's list has the
/// enemy's casts among the unit's actions, as without the hero level, and no NO_CAST
TEST_F(MCTSTreeReuseTest, EnemyHeroCastsStayInItsUnitsList)
{
	CMCTSBattleAI::Settings settings;
	settings.iterations = 30;
	settings.maxMs = 60000;
	settings.rolloutRounds = 1;
	settings.reuseTree = true;
	settings.actionSet = CMCTSBattleAI::Settings::ActionSet::REDUCED;
	settings.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	settings.heroLevel = true;
	setUpBattle(settings, nullptr);
	teachSpell(defenderSideHero, SpellID::SLOW);
	defenderSideHero->mana = 999;

	decide();
	// the first unit of pikemen: its hero casts Slow on the griffins, then the unit defends
	const CStack * caster = battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId());
	ASSERT_EQ(caster->unitSide(), BattleSide::DEFENDER);
	play(BattleAction::makeHeroSpell(BattleSide::DEFENDER, {battle::Destination(griffin)}, SpellID::SLOW));
	ASSERT_EQ(battle()->battleActiveUnit()->unitId(), caster->unitId());
	defendUntilGriffin();

	// the griffins' decision of the next round sees the cast in the battle's log; then an enemy unit acts, whose hero
	// may cast again in this round
	decide();
	const CStack * pikemen = battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId());
	ASSERT_EQ(pikemen->unitSide(), BattleSide::DEFENDER);
	const auto actions = ai->treeActions(BattleID(0), pikemen);
	EXPECT_TRUE(std::ranges::none_of(actions, [](const MCTSAction & a) { return a.kind == MCTSAction::Kind::NO_CAST; }));
	EXPECT_TRUE(std::ranges::any_of(actions, [](const MCTSAction & a) { return a.kind == MCTSAction::Kind::HERO_SPELL && a.spell == SpellID(SpellID::SLOW); }));
	EXPECT_TRUE(std::ranges::any_of(actions, [](const MCTSAction & a) { return a.kind == MCTSAction::Kind::DEFEND; }));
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
