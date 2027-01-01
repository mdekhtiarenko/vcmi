/*
 * ModelBonusListLifetimeTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * A unit of the search model (StackWithBonuses) builds the list of its bonuses on every call. Code that walks
 * such a list with `for(x : *unit->getBonusesOfType(...))` frees it before the first step, and reads freed
 * memory. This test collects the event reactions of a model unit that carries one temporary bonus, as the search
 * does for every attack; under AddressSanitizer it reports the freed list, in a normal build it checks the result.
 *
 * Needs the test data of the upstream CI (vcmi-test-data heroes3.7z), as the server battle tests do.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#include "../server/battles/BattleTestFixture.h"

#ifdef ENABLE_MCTS_AI
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#include "AI/BattleModel/StackWithBonuses.h"
#include "lib/callback/AIFactory.h"
#include "lib/callback/CBattleGameInterface.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/CStack.h"
#include "lib/bonuses/Bonus.h"
#include "lib/bonuses/BonusParameters.h"
#include "lib/constants/EntityIdentifiers.h"
#include "server/CGameHandler.h"

namespace test
{

using BattleModel::HypotheticBattle;
using BattleModel::StackWithBonuses;

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};

class ModelBonusListLifetimeTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;
	const CStack * ourUnit = nullptr;
	const CStack * enemyUnit = nullptr;

	void setUpBattle()
	{
		startGame();
		startBattle();
		battle()->stacks.clear();
		ourUnit = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 5), 10);
		enemyUnit = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 5), 10);
		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = AIFactory::createBattleAI("MCTSBattleAI");
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
		ASSERT_NE(mcts, nullptr);
	}
};
}

TEST_F(ModelBonusListLifetimeTest, EventReactionsOfAModelUnitWithATemporaryBonus)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const uint32_t id = ourUnit->unitId();

	auto reaction = std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::ON_COMBAT_EVENT, BonusSource::OTHER, 7, BonusSourceID());
	reaction->subtype = BonusCustomSubtype(static_cast<int>(BattleEventType::AFTER_ATTACKED));
	reaction->parameters = std::make_shared<BonusParameters>(BonusParametersOnCombatEvent());
	hb->addUnitBonus(id, {*reaction});

	const battle::Unit * modelUnit = hb->battleGetUnitByID(id);
	ASSERT_NE(modelUnit, nullptr);
	std::vector<HypotheticBattle::EventTrigger> pending;
	hb->collectEventTriggers(pending, BattleEventType::AFTER_ATTACKED, modelUnit, hb->battleGetUnitByID(enemyUnit->unitId()));

	ASSERT_EQ(pending.size(), 1u);
	EXPECT_EQ(pending[0].self, id);
	EXPECT_EQ(pending[0].bonus->val, 7);
	EXPECT_EQ(pending[0].script, nullptr);

	// another event has no reaction
	pending.clear();
	hb->collectEventTriggers(pending, BattleEventType::BEFORE_ATTACK, modelUnit, nullptr);
	EXPECT_TRUE(pending.empty());
}

TEST_F(ModelBonusListLifetimeTest, ScriptedEventTriggersOfAModelUnitAreWalked)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const uint32_t id = ourUnit->unitId();

	// a script trigger without a script: the loop over the unit's BATTLE_EVENT_TRIGGER bonuses reads it and skips it.
	// (the test setup loads no battle scripts, so a real script id would be skipped the same way)
	auto trigger = std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::BATTLE_EVENT_TRIGGER, BonusSource::OTHER, 1, BonusSourceID());
	trigger->subtype = BonusCustomSubtype(ScriptID::NONE.getNum());
	hb->addUnitBonus(id, {*trigger});
	ASSERT_TRUE(hb->battleGetUnitByID(id)->hasBonusOfType(BonusType::BATTLE_EVENT_TRIGGER));

	std::vector<HypotheticBattle::EventTrigger> pending;
	hb->collectEventTriggers(pending, BattleEventType::AFTER_ATTACKED, hb->battleGetUnitByID(id), hb->battleGetUnitByID(enemyUnit->unitId()));

	EXPECT_TRUE(pending.empty());
}

TEST_F(ModelBonusListLifetimeTest, BindingIsBrokenWhenTheBinderIsNotAdjacent)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const uint32_t id = ourUnit->unitId();

	// the units stand far apart, so the binder is not adjacent: removeBrokenBindings walks the unit's binding bonuses
	auto binding = std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::BIND_EFFECT, BonusSource::OTHER, 1, BonusSourceID());
	binding->parameters = std::make_shared<BonusParameters>(static_cast<int32_t>(enemyUnit->unitId()));
	hb->addUnitBonus(id, {*binding});
	ASSERT_TRUE(hb->battleGetUnitByID(id)->hasBonusOfType(BonusType::BIND_EFFECT));

	hb->removeBrokenBindings();

	EXPECT_FALSE(hb->battleGetUnitByID(id)->hasBonusOfType(BonusType::BIND_EFFECT));
}

}

#endif
