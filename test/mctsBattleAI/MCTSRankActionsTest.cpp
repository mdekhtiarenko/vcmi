/*
 * MCTSRankActionsTest.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * MCTSBattleAI::rankActions, the tier order and prior that the search's selection strategies widen over, the
 * "expandall" selection: every root action is tried once, in list order, before any is tried again, and the "pw"
 * selection: a node gets k(n) children in widenOrder besides the always-keep actions (defend, wait, the unit's own
 * spells), which take no place in k. Also the settings the "pw" variables give, and that a stats file changes no
 * decision.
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

#include <filesystem>
#include <fstream>
#include <sstream>

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};

/// Sets an environment variable for the life of the object and puts back what it was
class ScopedEnv
{
	std::string name;
	std::optional<std::string> old;

	static void put(const std::string & variable, const std::optional<std::string> & value)
	{
#ifdef VCMI_WINDOWS
		_putenv_s(variable.c_str(), value ? value->c_str() : "");
#else
		if(value)
			setenv(variable.c_str(), value->c_str(), 1);
		else
			unsetenv(variable.c_str());
#endif
	}

public:
	ScopedEnv(std::string variable, const std::string & value)
		: name(std::move(variable))
	{
		if(const char * current = std::getenv(name.c_str()))
			old = current;
		put(name, value);
	}
	~ScopedEnv() { put(name, old); }
	ScopedEnv(const ScopedEnv &) = delete;
	ScopedEnv & operator=(const ScopedEnv &) = delete;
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
	const CStack * ogreMagi = nullptr;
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

	/// Our griffins in reach of a lone pikeman and of a unit of 25 pikemen; our hero knows no spell. The griffins act
	/// first.
	void setUpAllInReach()
	{
		startGame();
		gameHandler->randomizer->setSeed(1);
		startBattle();
		battle()->stacks.clear();
		griffin = addStack(BattleSide::ATTACKER, creatureByName("core:griffin"), BattleHex(1, 5), 8);
		lonePikeman = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(5, 5), 1);
		pikemen = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(3, 8), 25);
		gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
		beginCombat();
		ASSERT_EQ(battle()->battleActiveUnit()->unitId(), griffin->unitId());
	}

	/// Our ogre magi, who can cast Bloodlust on themselves or our pikemen, in reach of a lone pikeman and out of reach of
	/// a unit of 25 pikemen; our hero knows no spell. The ogre magi act first.
	void setUpOgreMagi()
	{
		startGame();
		gameHandler->randomizer->setSeed(1);
		startBattle();
		battle()->stacks.clear();
		ogreMagi = addStack(BattleSide::ATTACKER, creatureByName("core:ogreMage"), BattleHex(1, 5), 10);
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(1, 8), 25);
		lonePikeman = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(4, 5), 1);
		pikemen = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 8), 25);
		gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
		beginCombat();
		ASSERT_EQ(battle()->battleActiveUnit()->unitId(), ogreMagi->unitId());
	}

	/// Settings without hero casts, as in the duels of a hero with no spellbook
	static CMCTSBattleAI::Settings noSpells()
	{
		CMCTSBattleAI::Settings settings;
		settings.heroSpells = false;
		return settings;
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

	/// One decision of the unit that acts first with these settings and `iterations` iterations, on a new tree
	CMCTSBattleAI::DecisionStats decide(CMCTSBattleAI::Settings settings, int iterations)
	{
		settings.iterations = iterations;
		settings.maxMs = 600000;
		settings.rolloutRounds = 1;
		settings.reuseTree = false;
		startAI(settings);
		ai->activeStack(BattleID(0), battle()->battleGetStackByID(battle()->battleActiveUnit()->unitId()));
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
	const auto kept = std::ranges::count_if(ranks, [](const MCTSActionRank & r) { return r.alwaysKeep; });
	ASSERT_GT(kept, 0);
	for(size_t i = 0; i < ranks.size(); ++i)
		if(ranks[i].alwaysKeep)
			EXPECT_GE(ranks[i].prior, 0.03 / static_cast<double>(kept) - 1e-12) << actions[i].toString();
	EXPECT_EQ(positions.size(), actions.size());
	EXPECT_EQ(*positions.begin(), 0);
	EXPECT_EQ(*positions.rbegin(), static_cast<int>(actions.size()) - 1);
}

/// Defend and wait are kept; moves, attacks and hero casts are not. The best attack on each enemy is in the BEST tier,
/// so it comes first among the actions a widening node opens through k(n), and one cast of every hero spell is in the
/// BEST or BASE tier
TEST_F(MCTSRankActionsTest, AlwaysKeepSetIsDefendWaitAndTheUnitsOwnActions)
{
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());

	std::map<uint32_t, size_t> bestAttack;
	std::map<SpellID, int> earlyCasts;
	std::set<SpellID> spells;
	int passive = 0;
	for(size_t i = 0; i < actions.size(); ++i)
	{
		const MCTSAction & a = actions[i];
		switch(a.kind)
		{
		case MCTSAction::Kind::DEFEND:
		case MCTSAction::Kind::WAIT:
			EXPECT_TRUE(ranks[i].alwaysKeep) << a.toString();
			passive++;
			break;
		case MCTSAction::Kind::MOVE:
			EXPECT_FALSE(ranks[i].alwaysKeep) << a.toString();
			break;
		case MCTSAction::Kind::ATTACK:
			EXPECT_FALSE(ranks[i].alwaysKeep) << a.toString();
			if(!bestAttack.contains(a.targetId) || a.rolloutValue > actions[bestAttack[a.targetId]].rolloutValue)
				bestAttack[a.targetId] = i;
			break;
		case MCTSAction::Kind::HERO_SPELL:
			EXPECT_FALSE(ranks[i].alwaysKeep) << a.toString();
			spells.insert(a.spell);
			if(ranks[i].tier == MCTSTier::BEST || ranks[i].tier == MCTSTier::BASE)
				earlyCasts[a.spell]++;
			break;
		default:
			EXPECT_TRUE(ranks[i].alwaysKeep) << a.toString();
			break;
		}
	}
	EXPECT_EQ(passive, 2);
	ASSERT_TRUE(bestAttack.contains(lonePikeman->unitId()));
	for(const auto & [target, index] : bestAttack)
		EXPECT_EQ(ranks[index].tier, MCTSTier::BEST) << actions[index].toString();
	ASSERT_TRUE(spells.contains(forceField));
	for(const auto & spell : spells)
		EXPECT_GE(earlyCasts[spell], 1) << spell.toSpell()->getJsonKey();
}

/// A unit's own spell casts are kept with defend and wait. Under "pw" a root visited n times has every kept action and
/// at most k(n) others: with |G| kept actions and I iterations, at most |G| + k(I) children
TEST_F(MCTSRankActionsTest, OwnSpellCastsAreKeptAndTakeNoPlaceInK)
{
	setUpOgreMagi();
	startAI(noSpells());
	const auto actions = ai->treeActions(BattleID(0), ogreMagi);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());
	int casts = 0;
	for(size_t i = 0; i < actions.size(); ++i)
	{
		const auto kind = actions[i].kind;
		const bool own = kind == MCTSAction::Kind::DEFEND || kind == MCTSAction::Kind::WAIT || kind == MCTSAction::Kind::CREATURE_SPELL;
		EXPECT_EQ(ranks[i].alwaysKeep, own) << actions[i].toString();
		if(kind == MCTSAction::Kind::CREATURE_SPELL)
			casts++;
	}
	ASSERT_GT(casts, 0);
	const int kept = casts + 2;

	CMCTSBattleAI::Settings widening = noSpells();
	widening.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	const int iterations = kept + 8;
	const auto pw = decide(widening, iterations);
	ASSERT_FALSE(pw.timedOut);
	ASSERT_EQ(pw.rootVisits.size(), actions.size());
	EXPECT_EQ(pw.widenKept, kept);
	EXPECT_EQ(pw.widenK, static_cast<int>(std::ceil(std::pow(iterations + 1.0, 0.5))));
	int keptTried = 0;
	int othersTried = 0;
	for(size_t i = 0; i < actions.size(); ++i)
		if(pw.rootVisits[i] > 0)
			(ranks[i].alwaysKeep ? keptTried : othersTried)++;
	EXPECT_EQ(keptTried, kept);
	EXPECT_GE(othersTried, 1);
	EXPECT_LE(othersTried, pw.widenK);
	EXPECT_LE(pw.widenTried, kept + pw.widenK);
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

/// An always-keep action listed behind its rank: "pw" tries it within rank + 1 iterations, because the actions before
/// it in widenOrder are exactly those ranked before it, and an always-keep action is open besides k(n); "expandall" with
/// as many iterations tries only the actions listed before it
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

/// "pw" with the always-keep actions open besides k(n) at the root (VCMI_MCTS_PW_KEEP 1, the default, and root) gives
/// the root every always-keep action and at most k(n) others, the first others in widenOrder, which start with the BEST
/// tier: the scored hero casts and the best attack; with KEEP 0 it gives the root at most k(n) children, the first in widenOrder
TEST_F(MCTSRankActionsTest, WideningKeepsTheRootWithinKOfN)
{
	using WidenKeep = CMCTSBattleAI::Settings::WidenKeep;
	setUpBattle();
	startAI(CMCTSBattleAI::Settings());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());
	const auto order = CMCTSBattleAI::widenOrder(ranks);
	ASSERT_EQ(order.size(), actions.size());

	std::vector<size_t> others; // actions not kept, in widenOrder
	for(const size_t i : order)
		if(!ranks[i].alwaysKeep)
			others.push_back(i);
	const int kept = static_cast<int>(actions.size() - others.size());
	// the best attack comes first among the others, after only the hero casts the quick estimate scores (Slow here)
	const auto firstAttack = std::ranges::find_if(others, [&actions](size_t i) { return actions[i].kind == MCTSAction::Kind::ATTACK; });
	ASSERT_NE(firstAttack, others.end());
	EXPECT_EQ(ranks[*firstAttack].tier, MCTSTier::BEST) << actions[*firstAttack].toString();
	for(auto it = others.begin(); it != firstAttack; ++it)
	{
		EXPECT_EQ(actions[*it].kind, MCTSAction::Kind::HERO_SPELL) << actions[*it].toString();
		EXPECT_EQ(ranks[*it].tier, MCTSTier::BEST) << actions[*it].toString();
	}
	const int iterations = kept + 20;
	const int k = static_cast<int>(std::ceil(std::pow(iterations + 1.0, 0.5)));
	ASSERT_LT(k + kept, static_cast<int>(actions.size()));

	CMCTSBattleAI::Settings widening;
	widening.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	widening.widenC = 1;
	widening.widenAlpha = 0.5;
	for(const auto keep : {WidenKeep::EVERY_NODE, WidenKeep::ROOT})
	{
		widening.widenKeep = keep;
		const auto pw = decide(widening, iterations);
		ASSERT_FALSE(pw.timedOut);
		ASSERT_EQ(pw.rootVisits.size(), actions.size());
		EXPECT_EQ(pw.widenK, k);
		EXPECT_EQ(pw.widenKept, kept);
		int keptTried = 0;
		int othersTried = 0;
		for(size_t i = 0; i < actions.size(); ++i)
			if(pw.rootVisits[i] > 0)
				(ranks[i].alwaysKeep ? keptTried : othersTried)++;
		EXPECT_EQ(keptTried, kept);
		EXPECT_GE(othersTried, 1);
		EXPECT_LE(othersTried, pw.widenK);
		EXPECT_EQ(pw.widenTried, keptTried + othersTried);
		EXPECT_LE(pw.widenTried, kept + pw.widenK);
		for(size_t position = 0; position < others.size(); ++position)
			EXPECT_EQ(pw.rootVisits[others[position]] > 0, static_cast<int>(position) < othersTried) << actions[others[position]].toString();
	}

	widening.widenKeep = WidenKeep::NONE;
	const auto strict = decide(widening, iterations);
	ASSERT_FALSE(strict.timedOut);
	ASSERT_EQ(strict.rootVisits.size(), actions.size());
	const auto tried = std::ranges::count_if(strict.rootVisits, [](int visits) { return visits > 0; });
	EXPECT_GE(tried, 1);
	EXPECT_LE(tried, strict.widenK);
	for(size_t position = 0; position < order.size(); ++position)
		EXPECT_EQ(strict.rootVisits[order[position]] > 0, static_cast<std::ptrdiff_t>(position) < tried) << actions[order[position]].toString();
}

/// widenOrder: the BEST actions outside the always-keep set by rank (the best attacks first), then the always-keep and
/// BASE actions by rank, then the ATTACK, SPELL and MOVE tiers in turns, each by rank
TEST(MCTSWidenOrderTest, BestAttacksFirstThenKeptThenTheOtherTiersTakeTurns)
{
	auto make = [](MCTSTier tier, bool keep, int rank)
	{
		MCTSActionRank r;
		r.tier = tier;
		r.alwaysKeep = keep;
		r.rank = rank;
		return r;
	};
	const std::vector<MCTSActionRank> ranks{
		make(MCTSTier::MOVE, false, 7),
		make(MCTSTier::BEST, false, 0), // the best attack on an enemy
		make(MCTSTier::ATTACK, false, 3),
		make(MCTSTier::BASE, false, 1), // a move towards an enemy out of reach
		make(MCTSTier::ATTACK, false, 4),
		make(MCTSTier::BASE, true, 2), // defend
		make(MCTSTier::MOVE, false, 6),
		make(MCTSTier::ATTACK, false, 5),
	};
	const std::vector<size_t> expected{1, 3, 5, 2, 6, 4, 0, 7};
	EXPECT_EQ(CMCTSBattleAI::widenOrder(ranks), expected);
}

namespace
{
/// Six legal actions in widenOrder: two best attacks, defend and wait (always kept), another attack, a move
std::vector<MCTSActionRank> widenStepRanks()
{
	auto make = [](MCTSTier tier, bool keep, int rank)
	{
		MCTSActionRank r;
		r.tier = tier;
		r.alwaysKeep = keep;
		r.rank = rank;
		return r;
	};
	return {
		make(MCTSTier::BEST, false, 0),
		make(MCTSTier::BEST, false, 1),
		make(MCTSTier::BASE, true, 2),
		make(MCTSTier::BASE, true, 3),
		make(MCTSTier::ATTACK, false, 4),
		make(MCTSTier::MOVE, false, 5),
	};
}

CMCTSBattleAI::Settings widenStepSettings(CMCTSBattleAI::Settings::WidenKeep keep)
{
	CMCTSBattleAI::Settings s;
	s.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	s.widenC = 1;
	s.widenAlpha = 0.5;
	s.widenKeep = keep;
	return s;
}
}

/// widenStep at a node with every action legal, k(n) = ceil(sqrt(n + 1)): the always-keep actions open besides the
/// k(n) others where VCMI_MCTS_PW_KEEP allows it (1: every node, root: the root only, 0: nowhere) and count in k
/// elsewhere; others open in widenOrder while fewer than k(n) of them have a child; then UCB1 (-1)
TEST(MCTSWidenStepTest, KeptActionsAndKOfNOthersOpenInWidenOrder)
{
	using WidenKeep = CMCTSBattleAI::Settings::WidenKeep;
	struct Case
	{
		std::string name;
		WidenKeep keep;
		bool atRoot;
		int visits;
		std::set<int> tried;
		int expected;
	};
	const std::vector<Case> cases{
		{"new node: the best attack", WidenKeep::EVERY_NODE, false, 0, {}, 0},
		{"k(0) = 1 is taken: defend besides k", WidenKeep::EVERY_NODE, false, 0, {0}, 2},
		{"KEEP 1 below the root, k(1) = 2 taken: defend besides k", WidenKeep::EVERY_NODE, false, 1, {0, 1}, 2},
		{"KEEP root below the root: defend counts in k", WidenKeep::ROOT, false, 1, {0, 1}, -1},
		{"KEEP root at the root: defend besides k", WidenKeep::ROOT, true, 1, {0, 1}, 2},
		{"KEEP 0 below the root: defend counts in k", WidenKeep::NONE, false, 1, {0, 1}, -1},
		{"KEEP 0 at the root: defend counts in k", WidenKeep::NONE, true, 1, {0, 1}, -1},
		{"KEEP 0, k(4) = 3: defend is next in widenOrder", WidenKeep::NONE, false, 4, {0, 1}, 2},
		{"KEEP root below the root, k(4) = 3 taken with defend", WidenKeep::ROOT, false, 4, {0, 1, 2}, -1},
		{"KEEP 1, k(3) = 2 taken by the others, kept ones tried", WidenKeep::EVERY_NODE, false, 3, {0, 1, 2, 3}, -1},
		{"KEEP 1, k(4) = 3: the next other in widenOrder", WidenKeep::EVERY_NODE, false, 4, {0, 1, 2, 3}, 4},
		{"k(100) = 11 above the list: the last untried", WidenKeep::EVERY_NODE, false, 100, {0, 1, 2, 3, 4}, 5},
		{"k(100) = 11 above the list, every action tried", WidenKeep::EVERY_NODE, false, 100, {0, 1, 2, 3, 4, 5}, -1},
	};
	const auto ranks = widenStepRanks();
	const std::vector<int> legalIndex{0, 1, 2, 3, 4, 5};
	for(const auto & c : cases)
	{
		std::vector<int> children(ranks.size(), -1);
		for(const int p : c.tried)
			children.at(p) = 1 + p;
		EXPECT_EQ(CMCTSBattleAI::widenStep(children, legalIndex, ranks, c.visits, c.atRoot, widenStepSettings(c.keep)), c.expected) << c.name;
	}
}

/// widenStep: a child whose action is not legal in this descent's state takes no place in k(n)
TEST(MCTSWidenStepTest, AChildNotLegalNowTakesNoPlaceInK)
{
	using WidenKeep = CMCTSBattleAI::Settings::WidenKeep;
	const auto ranks = widenStepRanks();
	// the node's action 0 has a child but is not legal now; its legal actions are 1-6, the first of them tried
	const std::vector<int> children{1, 2, -1, -1, -1, -1, -1};
	const std::vector<int> legalIndex{1, 2, 3, 4, 5, 6};
	const auto settings = widenStepSettings(WidenKeep::NONE);
	// k(1) = 2 with one legal child: the second best attack opens
	EXPECT_EQ(CMCTSBattleAI::widenStep(children, legalIndex, ranks, 1, false, settings), 1);
	// the same node with action 0 legal again and first in widenOrder: two children fill k(1)
	auto withStale = ranks;
	withStale.insert(withStale.begin(), ranks.front());
	for(size_t p = 1; p < withStale.size(); ++p)
		withStale[p].rank++;
	EXPECT_EQ(CMCTSBattleAI::widenStep(children, {0, 1, 2, 3, 4, 5, 6}, withStale, 1, false, settings), -1);
}

/// With every enemy in reach "pw" still tries a move at a small budget, because the other hexes of the attacks and the
/// moves take turns in widenOrder after the best attacks
TEST_F(MCTSRankActionsTest, WideningTriesAMoveWhenEveryEnemyIsInReach)
{
	setUpAllInReach();
	startAI(noSpells());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const auto ranks = rank(actions);
	ASSERT_EQ(ranks.size(), actions.size());
	std::set<uint32_t> targets;
	for(size_t i = 0; i < actions.size(); ++i)
	{
		ASSERT_NE(actions[i].kind, MCTSAction::Kind::HERO_SPELL) << actions[i].toString();
		if(actions[i].kind == MCTSAction::Kind::ATTACK)
			targets.insert(actions[i].targetId);
		if(actions[i].kind == MCTSAction::Kind::MOVE)
			EXPECT_FALSE(ranks[i].alwaysKeep) << actions[i].toString();
	}
	ASSERT_EQ(targets, (std::set<uint32_t>{lonePikeman->unitId(), pikemen->unitId()}));

	CMCTSBattleAI::Settings widening = noSpells();
	widening.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	widening.widenC = 1;
	const auto pw = decide(widening, 40);
	ASSERT_FALSE(pw.timedOut);
	ASSERT_EQ(pw.rootVisits.size(), actions.size());
	int movesTried = 0;
	for(size_t i = 0; i < actions.size(); ++i)
		if(actions[i].kind == MCTSAction::Kind::MOVE && pw.rootVisits[i] > 0)
			movesTried++;
	EXPECT_GE(movesTried, 1);
}

/// With more root actions than iterations, "expandall" gives every tried root action one visit and picks the first
/// action of the list; "pw" spreads the budget over the always-keep actions and k(n) others, so the action it picks
/// has more than one visit
TEST_F(MCTSRankActionsTest, WideningGivesTheChosenActionMoreThanOneVisit)
{
	setUpAllInReach();
	startAI(noSpells());
	const auto actions = ai->treeActions(BattleID(0), griffin);
	const int iterations = 50;
	ASSERT_GT(static_cast<int>(actions.size()), iterations);

	const auto all = decide(noSpells(), iterations);
	ASSERT_FALSE(all.timedOut);
	EXPECT_EQ(all.chosenVisits, 1);
	EXPECT_EQ(all.chosen, actions.front().toString());

	CMCTSBattleAI::Settings widening = noSpells();
	widening.selection = CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING;
	const auto pw = decide(widening, iterations);
	ASSERT_FALSE(pw.timedOut);
	EXPECT_LT(pw.widenTried, iterations / 2);
	EXPECT_GT(pw.chosenVisits, 1);
	EXPECT_EQ(pw.ties, std::ranges::count(pw.rootVisits, pw.chosenVisits));
}

/// The stats file changes no decision: with and without it the same action is picked with the same visits and mean,
/// and the line has the fields the duel harness reads
TEST_F(MCTSRankActionsTest, StatsFileChangesNoDecision)
{
	setUpBattle();
	const auto path = std::filesystem::temp_directory_path() / "vcmi-mcts-rank-actions-stats.txt";
	for(const auto selection : {CMCTSBattleAI::Settings::Selection::EXPAND_ALL, CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING})
	{
		std::filesystem::remove(path);
		CMCTSBattleAI::Settings settings;
		settings.selection = selection;
		const auto without = decide(settings, 30);
		settings.statsFile = path.string();
		const auto with = decide(settings, 30);
		ASSERT_FALSE(without.timedOut);
		ASSERT_FALSE(with.timedOut);
		EXPECT_EQ(with.chosen, without.chosen);
		EXPECT_EQ(with.chosenVisits, without.chosenVisits);
		EXPECT_DOUBLE_EQ(with.chosenMean, without.chosenMean);
		EXPECT_EQ(with.rootVisits, without.rootVisits);
		EXPECT_GE(with.chosenRank, 0);
		EXPECT_LT(with.chosenRank, with.actions);

		std::ifstream in(path);
		ASSERT_TRUE(in.good()) << path;
		std::stringstream text;
		text << in.rdbuf();
		const std::string line = text.str();
		std::vector<std::string> fields{" sumsq=", " rank=", " attacks=", " moves=", " unitspells=", " passive="};
		if(selection == CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING)
			fields.insert(fields.end(), {" pwk=", " pwtried=", " pwkeep=", " ties="});
		for(const auto & field : fields)
			EXPECT_NE(line.find(field), std::string::npos) << field << " in " << line;
	}
	std::filesystem::remove(path);
}

/// VCMI_MCTS_SELECT=pw and the VCMI_MCTS_PW_* variables reach the settings; under "pw" a value that is not a number or
/// out of range throws, under "expandall" the VCMI_MCTS_PW_* variables are not read
TEST(MCTSSettingsTest, WideningVariablesReachTheSettings)
{
	using Settings = CMCTSBattleAI::Settings;
	{
		ScopedEnv strategy("VCMI_MCTS_SELECT", "");
		ScopedEnv c("VCMI_MCTS_PW_C", "");
		ScopedEnv alpha("VCMI_MCTS_PW_ALPHA", "");
		ScopedEnv keep("VCMI_MCTS_PW_KEEP", "");
		const Settings s = Settings::fromEnvironment();
		EXPECT_EQ(s.selection, Settings::Selection::EXPAND_ALL);
		EXPECT_EQ(s.widenC, 1.0);
		EXPECT_EQ(s.widenAlpha, 0.5);
		EXPECT_EQ(s.widenKeep, Settings::WidenKeep::EVERY_NODE);
	}
	{
		ScopedEnv strategy("VCMI_MCTS_SELECT", "pw");
		ScopedEnv c("VCMI_MCTS_PW_C", "1.5");
		ScopedEnv alpha("VCMI_MCTS_PW_ALPHA", "0.25");
		ScopedEnv keep("VCMI_MCTS_PW_KEEP", "0");
		const Settings s = Settings::fromEnvironment();
		EXPECT_EQ(s.selection, Settings::Selection::PROGRESSIVE_WIDENING);
		EXPECT_EQ(s.widenC, 1.5);
		EXPECT_EQ(s.widenAlpha, 0.25);
		EXPECT_EQ(s.widenKeep, Settings::WidenKeep::NONE);
	}
	{
		ScopedEnv strategy("VCMI_MCTS_SELECT", "pw");
		ScopedEnv keep("VCMI_MCTS_PW_KEEP", "root");
		EXPECT_EQ(Settings::fromEnvironment().widenKeep, Settings::WidenKeep::ROOT);
	}
	{
		ScopedEnv strategy("VCMI_MCTS_SELECT", "widen");
		EXPECT_THROW(Settings::fromEnvironment(), std::runtime_error);
	}
	const std::vector<std::pair<std::string, std::string>> wrong{
		{"VCMI_MCTS_PW_C", "2abc"},
		{"VCMI_MCTS_PW_C", "0"},
		{"VCMI_MCTS_PW_ALPHA", "1.5"},
		{"VCMI_MCTS_PW_KEEP", "false"},
	};
	for(const auto & [name, value] : wrong)
	{
		ScopedEnv set(name, value);
		{
			ScopedEnv strategy("VCMI_MCTS_SELECT", "pw");
			EXPECT_THROW(Settings::fromEnvironment(), std::runtime_error) << name << "=" << value;
		}
		ScopedEnv strategy("VCMI_MCTS_SELECT", "");
		EXPECT_NO_THROW(Settings::fromEnvironment()) << name << "=" << value << " under expandall";
	}
}

/// VCMI_MCTS_DMG_MEMO only saves repeated runs of the damage scripts: a search with the memo makes the same decision,
/// with the same visits and means, as without it, in the battle with spells, with "expandall" and with "pw"; and the
/// search asks the memo only when it is on
TEST_F(MCTSRankActionsTest, DamageMemoSearchesAsWithout)
{
	setUpBattle();
	using S = CMCTSBattleAI::Settings;
	for(const auto selection : {S::Selection::EXPAND_ALL, S::Selection::PROGRESSIVE_WIDENING})
	{
		S settings;
		settings.selection = selection;
		const auto off = decide(settings, 40);
		settings.damageMemo = true;
		const auto on = decide(settings, 40);
		const auto name = selection == S::Selection::EXPAND_ALL ? "expandall" : "pw";
		EXPECT_EQ(on.chosen, off.chosen) << name;
		EXPECT_EQ(on.chosenVisits, off.chosenVisits) << name;
		EXPECT_EQ(on.chosenMean, off.chosenMean) << name;
		EXPECT_EQ(on.nodes, off.nodes) << name;
		EXPECT_EQ(on.rootVisits, off.rootVisits) << name;
		EXPECT_EQ(off.memoHits + off.memoMisses, 0) << name;
		// the memo is asked; this battle repeats no estimate, so it computes every one (DamageMemoTest has repeats)
		EXPECT_GT(on.memoMisses, 0) << name;
	}
}

#endif
