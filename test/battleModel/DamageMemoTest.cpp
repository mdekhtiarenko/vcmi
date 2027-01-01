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

}

#endif
