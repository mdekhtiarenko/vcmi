/*
 * MCTSBonusListLifetimeTest.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * The units MCTSBattleAI plans with belong to its battle model, which builds the list of a unit's bonuses on every
 * call. A loop `for(x : *unit->getBonusesOfType(...))` over such a list frees it before the first step and reads
 * freed memory. This test asks which spells a master genie may cast at a unit that already carries Bless as a spell
 * effect: the answer reads the unit's spell effects. Under AddressSanitizer it reports the freed list; in a normal
 * build it checks that the active spell is left out.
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
#include "lib/spells/CSpellHandler.h"
#include "server/CGameHandler.h"

namespace test
{

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};

class MCTSBonusListLifetimeTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;
	const CStack * caster = nullptr;
	const CStack * subject = nullptr;

	void setUpBattle()
	{
		startGame();
		startBattle();
		battle()->stacks.clear();
		caster = addStack(BattleSide::ATTACKER, creatureByName("core:masterGenie"), BattleHex(2, 5), 5);
		subject = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 7), 10);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 5), 10);
		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = AIFactory::createBattleAI("MCTSBattleAI");
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
		ASSERT_NE(mcts, nullptr);
	}

	static bool offers(const std::vector<const CSpell *> & spells, SpellID id)
	{
		return std::any_of(spells.begin(), spells.end(), [id](const CSpell * s) { return s->getId() == id; });
	}
};
}

TEST_F(MCTSBonusListLifetimeTest, GenieDoesNotOfferASpellTheUnitAlreadyHas)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const battle::Unit * modelCaster = hb->battleGetUnitByID(caster->unitId());
	ASSERT_NE(modelCaster, nullptr);

	EXPECT_TRUE(offers(CMCTSBattleAI::genieSpells(*hb, modelCaster, hb->battleGetUnitByID(subject->unitId())), SpellID::BLESS));

	auto bless = std::make_shared<Bonus>(BonusDuration::N_TURNS, BonusType::PRIMARY_SKILL, BonusSource::SPELL_EFFECT, 1, BonusSourceID(SpellWithMasteryID(MasteryLevel::BASIC, SpellID::BLESS)));
	bless->turnsRemain = 3;
	hb->addUnitBonus(subject->unitId(), {*bless});
	EXPECT_FALSE(offers(CMCTSBattleAI::genieSpells(*hb, modelCaster, hb->battleGetUnitByID(subject->unitId())), SpellID::BLESS));
}

}

#endif
