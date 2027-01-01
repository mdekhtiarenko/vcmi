/*
 * DamageMemoTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * The damage memo of our battle model (DamageMemo, VCMI_MCTS_DMG_MEMO) only saves repeated runs of the damage
 * scripts: PotentialTargets lists the same attacks with the same values whether the memo is on or off.
 * The position has double attacks, a double shot, an attack on all adjacent units and enemy shooters next to
 * the hexes melee attackers attack from, so that the memo returns stored estimates.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#include "../server/battles/BattleTestFixture.h"

#ifdef ENABLE_MCTS_AI
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#include "AI/BattleModel/PotentialTargets.h"
#include "AI/BattleModel/StackWithBonuses.h"
#include "lib/callback/AIFactory.h"
#include "lib/callback/CBattleGameInterface.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/battle/CPlayerBattleCallback.h"
#include "server/CGameHandler.h"

namespace test
{

using BattleModel::AttackPossibility;
using BattleModel::DamageCache;
using BattleModel::PotentialTargets;

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};

void expectSameAttack(const AttackPossibility & expected, const AttackPossibility & actual, const std::string & where)
{
	EXPECT_EQ(expected.from.toInt(), actual.from.toInt()) << where;
	EXPECT_EQ(expected.dest.toInt(), actual.dest.toInt()) << where;
	EXPECT_EQ(expected.attack.defender->unitId(), actual.attack.defender->unitId()) << where;
	EXPECT_EQ(expected.attack.shooting, actual.attack.shooting) << where;
	EXPECT_EQ(expected.attack.chargeDistance, actual.attack.chargeDistance) << where;
	EXPECT_EQ(expected.defenderDamageReduce, actual.defenderDamageReduce) << where;
	EXPECT_EQ(expected.attackerDamageReduce, actual.attackerDamageReduce) << where;
	EXPECT_EQ(expected.collateralDamageReduce, actual.collateralDamageReduce) << where;
	EXPECT_EQ(expected.shootersBlockedDmg, actual.shootersBlockedDmg) << where;
	EXPECT_EQ(expected.defenderDead, actual.defenderDead) << where;
	EXPECT_EQ(expected.defenderRetaliated, actual.defenderRetaliated) << where;
	ASSERT_EQ(expected.attackerState == nullptr, actual.attackerState == nullptr) << where;
	if(expected.attackerState)
		EXPECT_EQ(expected.attackerState->getAvailableHealth(), actual.attackerState->getAvailableHealth()) << where;
	ASSERT_EQ(expected.affectedUnits.size(), actual.affectedUnits.size()) << where;
	for(size_t i = 0; i < expected.affectedUnits.size(); ++i)
	{
		EXPECT_EQ(expected.affectedUnits[i]->unitId(), actual.affectedUnits[i]->unitId()) << where << ", affected unit " << i;
		EXPECT_EQ(expected.affectedUnits[i]->getAvailableHealth(), actual.affectedUnits[i]->getAvailableHealth()) << where << ", affected unit " << i;
	}
}
}

class DamageMemoTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;

	void setUpBattle()
	{
		startGame();
		startBattle();
		battle()->stacks.clear();
		addStack(BattleSide::ATTACKER, creatureByName("core:crusader"), BattleHex(5, 5), 10);
		addStack(BattleSide::ATTACKER, creatureByName("core:redDragon"), BattleHex(2, 2), 2);
		addStack(BattleSide::ATTACKER, creatureByName("core:chaosHydra"), BattleHex(2, 8), 3);
		addStack(BattleSide::ATTACKER, creatureByName("core:marksman"), BattleHex(1, 5), 10);
		addStack(BattleSide::DEFENDER, creatureByName("core:grandElf"), BattleHex(8, 5), 10);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(8, 4), 20);
		addStack(BattleSide::DEFENDER, creatureByName("core:crusader"), BattleHex(9, 6), 10);

		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = AIFactory::createBattleAI("MCTSBattleAI");
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
		ASSERT_NE(mcts, nullptr);
	}

	/// One decision of the crusader with these settings, ended by 40 iterations and not by the time cap
	CMCTSBattleAI::DecisionStats decide(CMCTSBattleAI::Settings settings)
	{
		settings.iterations = 40;
		settings.maxMs = 600000;
		settings.rolloutRounds = 1;
		settings.reuseTree = false;
		auto search = std::make_shared<CMCTSBattleAI>(settings);
		search->initBattleInterface(gameHandler, callback);
		search->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		// the crusader acts: it can strike the pikemen or the elves, from several hexes each
		search->activeStack(BattleID(0), battle()->battleGetStackByID(battle()->battleGetUnitByPos(BattleHex(5, 5))->unitId()));
		return search->decisions.at(0);
	}
};

TEST_F(DamageMemoTest, SameAttacksWithAndWithoutMemo)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));

	size_t attacks = 0;
	int64_t hits = 0;
	for(const battle::Unit * unit : hb->battleGetUnitsIf([](const battle::Unit * u) { return u->alive(); }))
	{
		// built for our side, as the search builds its cache: the battle is seen through our player, who may not
		// ask for the obstacles the enemy sees
		DamageCache plainCache;
		plainCache.buildDamageCache(hb, BattleSide::ATTACKER);
		DamageCache memoCache;
		memoCache.buildDamageCache(hb, BattleSide::ATTACKER);
		memoCache.memoDamage = true;

		const PotentialTargets expected(unit, plainCache, hb);
		const PotentialTargets actual(unit, memoCache, hb);

		hits += memoCache.memoCounts.hits;
		attacks += expected.possibleAttacks.size();

		ASSERT_EQ(expected.possibleAttacks.size(), actual.possibleAttacks.size()) << "unit " << unit->unitId();
		for(size_t i = 0; i < expected.possibleAttacks.size(); ++i)
			expectSameAttack(expected.possibleAttacks[i], actual.possibleAttacks[i], "unit " + std::to_string(unit->unitId()) + ", attack " + std::to_string(i));

		ASSERT_EQ(expected.unreachableEnemies.size(), actual.unreachableEnemies.size()) << "unit " << unit->unitId();
		for(size_t i = 0; i < expected.unreachableEnemies.size(); ++i)
			EXPECT_EQ(expected.unreachableEnemies[i]->unitId(), actual.unreachableEnemies[i]->unitId()) << "unit " << unit->unitId();
	}

	EXPECT_GT(attacks, 0u) << "The position has no attacks to compare";
	EXPECT_GT(hits, 0) << "The position repeats damage estimates, so the memo must return stored ones";
}

/// Every field of the memo's key matters: one memo asked the same attack with one field changed at a time gives, for
/// each, the estimate a fresh calculation gives, which differs from that of the unchanged attack. A field left out of
/// the key would return the unchanged attack's stored estimate instead
TEST_F(DamageMemoTest, EachKeyFieldGivesItsOwnEstimate)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const battle::Unit * crusader = hb->battleGetUnitByPos(BattleHex(5, 5));
	const battle::Unit * marksman = hb->battleGetUnitByPos(BattleHex(1, 5));
	const battle::Unit * pikemen = hb->battleGetUnitByPos(BattleHex(8, 4));
	const battle::Unit * elves = hb->battleGetUnitByPos(BattleHex(8, 5));
	ASSERT_TRUE(crusader && marksman && pikemen && elves);

	auto same = [](const DamageEstimation & a, const DamageEstimation & b)
	{
		return a.damage.min == b.damage.min && a.damage.max == b.damage.max && a.kills.min == b.kills.min && a.kills.max == b.kills.max;
	};

	struct Variant
	{
		std::string name;
		BattleAttackInfo info;
	};
	const BattleAttackInfo melee(crusader, pikemen, 0, false);
	const BattleAttackInfo shot(marksman, elves, 0, true);
	std::vector<Variant> variants{{"melee", melee}, {"shot", shot}};
	auto add = [&variants](const std::string & name, BattleAttackInfo info, auto change)
	{
		change(info);
		variants.push_back({name, info});
	};
	add("other defender", melee, [&](BattleAttackInfo & a) { a.defender = elves; });
	add("other attacker", melee, [&](BattleAttackInfo & a) { a.attacker = marksman; });
	add("lucky", melee, [](BattleAttackInfo & a) { a.luckyStrike = true; });
	add("unlucky", melee, [](BattleAttackInfo & a) { a.unluckyStrike = true; });
	add("death blow", melee, [](BattleAttackInfo & a) { a.deathBlow = true; });
	add("double damage", melee, [](BattleAttackInfo & a) { a.doubleDamage = true; });
	add("shot in melee", shot, [](BattleAttackInfo & a) { a.shooting = false; });
	add("shot from far", shot, [](BattleAttackInfo & a) { a.attackerPos = BattleHex(0, 5); a.defenderPos = BattleHex(16, 5); });

	BattleModel::DamageMemoCounts counts;
	BattleModel::DamageMemo memo(counts);
	for(const bool withRetaliation : {false, true})
		for(const auto & v : variants)
		{
			DamageEstimation freshRetaliation;
			DamageEstimation memoRetaliation;
			const auto fresh = hb->battleEstimateDamage(v.info, withRetaliation ? &freshRetaliation : nullptr);
			const auto stored = memo.estimate(*hb, v.info, withRetaliation ? &memoRetaliation : nullptr);
			EXPECT_TRUE(same(fresh, stored)) << v.name << (withRetaliation ? ", with retaliation" : "");
			if(withRetaliation)
				EXPECT_TRUE(same(freshRetaliation, memoRetaliation)) << v.name << ", retaliation";
		}
	// each changed field changes the estimate, else the test could not see it left out of the key. Double damage is
	// the exception: this estimate does not read it, so it only has to give the fresh estimate
	for(size_t i = 2; i < variants.size(); ++i)
	{
		if(variants[i].name == "double damage")
			continue;
		const auto & base = variants[i].name.rfind("shot ", 0) == 0 ? shot : melee;
		EXPECT_FALSE(same(hb->battleEstimateDamage(variants[i].info), hb->battleEstimateDamage(base))) << variants[i].name;
	}
	EXPECT_EQ(counts.hits, 0);
	EXPECT_EQ(counts.misses, 2 * static_cast<int64_t>(variants.size()));
}

/// With the memo a search makes the same decision, with the same visits, means and tree, as without it, under
/// "expandall" and "pw", in this position that repeats estimates, where the memo returns stored ones. The same play
/// holds while the iteration budget ends the search; with a time cap a faster search may run more iterations
TEST_F(DamageMemoTest, SearchPlaysTheSameWithTheMemo)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	using S = CMCTSBattleAI::Settings;
	for(const auto selection : {S::Selection::EXPAND_ALL, S::Selection::PROGRESSIVE_WIDENING})
	{
		S settings;
		settings.selection = selection;
		const auto off = decide(settings);
		settings.damageMemo = true;
		const auto on = decide(settings);
		const auto name = selection == S::Selection::EXPAND_ALL ? "expandall" : "pw";
		EXPECT_EQ(on.chosen, off.chosen) << name;
		EXPECT_EQ(on.chosenVisits, off.chosenVisits) << name;
		EXPECT_EQ(on.chosenMean, off.chosenMean) << name;
		EXPECT_EQ(on.nodes, off.nodes) << name;
		EXPECT_EQ(on.rootVisits, off.rootVisits) << name;
		EXPECT_EQ(off.memoHits + off.memoMisses, 0) << name;
		EXPECT_GT(on.memoHits, 0) << name;
	}
}

}

#endif
