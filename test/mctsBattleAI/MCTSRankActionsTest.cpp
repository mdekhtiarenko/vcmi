/*
 * MCTSRankActionsTest.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * MCTSBattleAI::rankActions, the tier order and prior that the search's selection strategies widen over, the
 * "expandall" selection: every root action is tried once, in list order, before any is tried again, and the "pw"
 * selection: the root gets k(n) children in rank order, besides the always-keep actions.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#ifdef ENABLE_MCTS_AI

#include "../server/battles/BattleTestFixture.h"
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#include "AI/BattleModel/AttackPossibility.h"
#include "AI/BattleModel/StackWithBonuses.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/callback/GameRandomizer.h"
#include "lib/battle/BattleAction.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/spells/CSpellHandler.h"
#include "server/CGameHandler.h"
#include "server/activities/ActivityProcessor.h"
#include "server/activities/BattleActivities.h"

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};
}

class MCTSRankActionsTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CMCTSBattleAI> ai;
	const CStack * griffin = nullptr;
	const CStack * lonePikeman = nullptr;
	const CStack * pikemen = nullptr;
	SpellID forceField;

	/// Our griffins in reach of a lone pikeman they kill and out of reach of a unit of 25 pikemen; our hero knows Slow,
	/// which the quick estimate scores, and Force Field, which it can't. The griffins act first.
	void setUpBattle()
	{
		startGame();
		gameHandler->randomizer->setSeed(1);
		startBattle();
		battle()->stacks.clear();
		griffin = addStack(BattleSide::ATTACKER, creatureByName("core:griffin"), BattleHex(1, 5), 8);
		lonePikeman = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(5, 5), 1);
		pikemen = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 8), 25);
		forceField = spellByName("forceField");
		teachSpell(attackerSideHero, forceField);
		teachSpell(attackerSideHero, spellByName("slow"));
		attackerSideHero->mana = 999;
		gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
		beginCombat();
		ASSERT_EQ(battle()->battleActiveUnit()->unitId(), griffin->unitId());
	}

	/// The AI of the attacker with these settings
	void startAI(const CMCTSBattleAI::Settings & settings)
	{
		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = std::make_shared<CMCTSBattleAI>(settings);
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	}

	/// One decision of the griffins with these settings and `iterations` iterations, on a new tree
	CMCTSBattleAI::DecisionStats decide(CMCTSBattleAI::Settings settings, int iterations)
	{
		settings.iterations = iterations;
		settings.maxMs = 600000;
		settings.rolloutRounds = 1;
		settings.reuseTree = false;
		startAI(settings);
		ai->activeStack(BattleID(0), griffin);
		return ai->decisions.at(0);
	}

	std::vector<MCTSActionRank> rank(const std::vector<MCTSAction> & actions) const
	{
		auto hb = ai->modelBattle(BattleID(0));
		BattleModel::DamageCache cache;
		cache.buildDamageCache(hb, BattleSide::ATTACKER);
		return CMCTSBattleAI::rankActions(*hb, actions, cache);
	}
};

TEST_F(MCTSRankActionsTest, KillingAttackRanksAboveEveryMove)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());

	// attacks are listed by attack value, so the first attack on the lone pikeman is the best one, which kills it
	const auto kill = std::ranges::find_if(actions, [this](const MCTSAction & a) { return a.kind == MCTSAction::Kind::ATTACK && a.targetId == lonePikeman->unitId(); });
	ASSERT_NE(kill, actions.end());
	const MCTSActionRank & killRank = ranks.at(static_cast<size_t>(kill - actions.begin()));
	EXPECT_EQ(killRank.tier, MCTSTier::BEST);
	int moves = 0;
	for(size_t i = 0; i < actions.size(); ++i)
		if(actions[i].kind == MCTSAction::Kind::MOVE)
		{
			EXPECT_LT(killRank.rank, ranks[i].rank) << actions[i].toString();
			moves++;
		}
	EXPECT_GT(moves, 0);
}

TEST_F(MCTSRankActionsTest, PriorsSumToOneAndRanksOrderTheList)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());

	double sum = 0;
	std::set<int> positions;
	for(size_t i = 0; i < ranks.size(); ++i)
	{
		EXPECT_GE(ranks[i].prior, 0.0) << actions[i].toString();
		EXPECT_LE(ranks[i].prior, 1.0) << actions[i].toString();
		sum += ranks[i].prior;
		positions.insert(ranks[i].rank);
		for(size_t j = 0; j < ranks.size(); ++j)
			if(ranks[i].tier < ranks[j].tier)
				EXPECT_LT(ranks[i].rank, ranks[j].rank) << actions[i].toString() << " / " << actions[j].toString();
	}
	EXPECT_NEAR(sum, 1.0, 1e-9);
	EXPECT_EQ(positions.size(), actions.size());
	EXPECT_EQ(*positions.begin(), 0);
	EXPECT_EQ(*positions.rbegin(), static_cast<int>(actions.size()) - 1);
}

/// Defend, wait, the best attack on each enemy and one cast of every hero spell are kept, a move is not
TEST_F(MCTSRankActionsTest, AlwaysKeepSetHasOneOfEachKind)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());

	std::map<uint32_t, double> bestAttackValue;
	std::map<uint32_t, int> keptAttacks;
	std::map<SpellID, int> keptCasts;
	std::set<SpellID> spells;
	for(size_t i = 0; i < actions.size(); ++i)
	{
		const MCTSAction & a = actions[i];
		switch(a.kind)
		{
		case MCTSAction::Kind::DEFEND:
		case MCTSAction::Kind::WAIT:
			EXPECT_TRUE(ranks[i].alwaysKeep) << a.toString();
			break;
		case MCTSAction::Kind::MOVE:
			EXPECT_FALSE(ranks[i].alwaysKeep) << a.toString();
			break;
		case MCTSAction::Kind::ATTACK:
			if(!bestAttackValue.contains(a.targetId) || a.rolloutValue > bestAttackValue[a.targetId])
				bestAttackValue[a.targetId] = a.rolloutValue;
			if(ranks[i].alwaysKeep)
				keptAttacks[a.targetId]++;
			break;
		case MCTSAction::Kind::HERO_SPELL:
			spells.insert(a.spell);
			if(ranks[i].alwaysKeep)
				keptCasts[a.spell]++;
			if(a.spellScore > 0)
				EXPECT_TRUE(ranks[i].alwaysKeep) << a.toString();
			break;
		default:
			break;
		}
	}
	for(size_t i = 0; i < actions.size(); ++i)
		if(actions[i].kind == MCTSAction::Kind::ATTACK && ranks[i].alwaysKeep)
			EXPECT_EQ(actions[i].rolloutValue, bestAttackValue.at(actions[i].targetId)) << actions[i].toString();

	EXPECT_EQ(bestAttackValue.size(), keptAttacks.size());
	for(const auto & [target, count] : keptAttacks)
		EXPECT_EQ(count, 1) << "attacks kept on unit " << target;
	ASSERT_TRUE(spells.contains(forceField));
	for(const auto & spell : spells)
		EXPECT_EQ(keptCasts[spell], 1) << spell.toSpell()->getJsonKey();
}

/// With no more iterations than root actions, every iteration adds the next root action's child, so each child has one
/// visit and the first action of the list is chosen
TEST_F(MCTSRankActionsTest, ExpandAllTriesEveryRootActionOnceInListOrder)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	ASSERT_GT(actions.size(), 1);

	CMCTSBattleAI::Settings settings;
	settings.iterations = static_cast<int>(actions.size());
	settings.maxMs = 600000;
	settings.rolloutRounds = 1;
	settings.reuseTree = false;
	startAI(settings);
	ai->activeStack(BattleID(0), griffin);

	ASSERT_EQ(ai->decisions.size(), 1);
	const auto & decision = ai->decisions[0];
	ASSERT_FALSE(decision.timedOut);
	EXPECT_EQ(decision.actions, static_cast<int>(actions.size()));
	EXPECT_EQ(decision.iterations, static_cast<int>(actions.size()));
	EXPECT_EQ(decision.nodes, static_cast<int>(actions.size()) + 1);
	EXPECT_EQ(decision.chosenVisits, 1);
	EXPECT_EQ(decision.chosen, actions.front().toString());
}

/// An always-keep action listed behind its rank: "pw" tries it within rank + 1 iterations, because every iteration adds
/// the root child of the allowed untried action first by rank and a kept action is always allowed; "expandall" with as
/// many iterations tries only the actions listed before it
TEST_F(MCTSRankActionsTest, WideningTriesAKeptActionThatExpandAllDoesNotReach)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());

	size_t target = 0;
	int gap = 0;
	for(size_t i = 0; i < actions.size(); ++i)
		if(ranks[i].alwaysKeep && static_cast<int>(i) - ranks[i].rank > gap)
		{
			gap = static_cast<int>(i) - ranks[i].rank;
			target = i;
		}
	ASSERT_GT(gap, 0);
	const int iterations = ranks[target].rank + 1;

	CMCTSBattleAI::Settings widening;
	widening.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	const auto pw = decide(widening, iterations);
	ASSERT_FALSE(pw.timedOut);
	ASSERT_EQ(pw.rootVisits.size(), actions.size());
	EXPECT_GT(pw.rootVisits[target], 0) << actions[target].toString();

	const auto all = decide(CMCTSBattleAI::Settings(), iterations);
	ASSERT_FALSE(all.timedOut);
	ASSERT_EQ(all.rootVisits.size(), actions.size());
	EXPECT_EQ(all.rootVisits[target], 0) << actions[target].toString();
	for(size_t i = 0; i < actions.size(); ++i)
		EXPECT_EQ(all.rootVisits[i], static_cast<int>(i) < iterations ? 1 : 0) << actions[i].toString();
}

/// "pw" gives the root every always-keep action and at most k(n) others, the first others by rank; without widenKeep
/// it gives the root at most k(n) children, the first in the order "always-keep actions first, then rank"
TEST_F(MCTSRankActionsTest, WideningKeepsTheRootWithinKOfN)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());

	std::vector<size_t> others; // actions not kept, by rank
	int kept = 0;
	for(size_t i = 0; i < actions.size(); ++i)
	{
		if(ranks[i].alwaysKeep)
			kept++;
		else
			others.push_back(i);
	}
	std::ranges::sort(others, [&ranks](size_t x, size_t y) { return ranks[x].rank < ranks[y].rank; });
	const int iterations = kept + 20;

	CMCTSBattleAI::Settings widening;
	widening.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	widening.widenC = 1;
	widening.widenAlpha = 0.5;
	const int k = static_cast<int>(std::ceil(std::pow(iterations + 1.0, 0.5)));
	ASSERT_LT(k + kept, static_cast<int>(actions.size()));

	const auto pw = decide(widening, iterations);
	ASSERT_FALSE(pw.timedOut);
	ASSERT_EQ(pw.rootVisits.size(), actions.size());
	EXPECT_EQ(pw.widenK, k);
	int keptTried = 0;
	int othersTried = 0;
	for(size_t i = 0; i < actions.size(); ++i)
		if(pw.rootVisits[i] > 0)
			(ranks[i].alwaysKeep ? keptTried : othersTried)++;
	EXPECT_EQ(keptTried, kept);
	EXPECT_GE(othersTried, 1);
	EXPECT_LE(othersTried, pw.widenK);
	for(size_t position = 0; position < others.size(); ++position)
		EXPECT_EQ(pw.rootVisits[others[position]] > 0, static_cast<int>(position) < othersTried) << actions[others[position]].toString();

	widening.widenKeep = false;
	const auto strict = decide(widening, iterations);
	ASSERT_FALSE(strict.timedOut);
	ASSERT_EQ(strict.rootVisits.size(), actions.size());
	std::vector<size_t> order(actions.size());
	std::iota(order.begin(), order.end(), 0);
	std::ranges::sort(order, [&ranks](size_t x, size_t y)
	{
		return std::make_pair(!ranks[x].alwaysKeep, ranks[x].rank) < std::make_pair(!ranks[y].alwaysKeep, ranks[y].rank);
	});
	const auto tried = std::ranges::count_if(strict.rootVisits, [](int visits) { return visits > 0; });
	EXPECT_GE(tried, 1);
	EXPECT_LE(tried, strict.widenK);
	for(size_t position = 0; position < order.size(); ++position)
		EXPECT_EQ(strict.rootVisits[order[position]] > 0, static_cast<std::ptrdiff_t>(position) < tried) << actions[order[position]].toString();
}

#endif
