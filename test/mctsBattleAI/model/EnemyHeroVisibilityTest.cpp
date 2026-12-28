/*
 * EnemyHeroVisibilityTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * The battle AI may know about the enemy hero only what a player sees in the battle window: that there is a
 * hero, its primary skills, mana, morale and luck (InfoAboutHero at the INBATTLE level), and the units on the
 * field with their bonuses. The enemy hero's spellbook, artifacts and secondary skills are hidden there.
 * MCTSBattleAI plans on a HypotheticBattle built over its player battle callback; this test checks that neither
 * gives out the enemy hero object, or the army object of the enemy side (the same hero), from which the hidden
 * data could be read.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#include "../../server/battles/BattleTestFixture.h"

#ifdef ENABLE_MCTS_AI
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#include "AI/MCTSBattleAI/model/StackWithBonuses.h"
#include "lib/callback/AIFactory.h"
#include "lib/callback/CBattleGameInterface.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/CStack.h"
#include "lib/battle/CPlayerBattleCallback.h"
#include "lib/gameState/InfoAboutArmy.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/entities/artifact/CArtHandler.h"
#include "lib/entities/artifact/CArtifact.h"
#include "lib/GameLibrary.h"
#include "server/CGameHandler.h"

namespace test
{

// the model under test is the search's own copy (AI/MCTSBattleAI/model); BattleAI keeps the model of clean VCMI
using MCTSModel::HypotheticBattle;
using MCTSModel::StackWithBonuses;

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};

const char * const visibilityRule =
	"The battle AI may know only what a player sees in the VCMI battle window. The enemy hero's spellbook, "
	"artifacts and secondary skills are hidden there, so the AI's battle model (HypotheticBattle, which "
	"MCTSBattleAI plans on) and its battle callback must not give out the enemy hero object, or the enemy "
	"side's army object (the same hero), through which they can be read. ";
}

class EnemyHeroVisibilityTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;
	const CStack * ourUnit = nullptr;
	const CStack * enemyUnit = nullptr;

	/// The attacker is our AI. The defending hero has a spellbook with a spell, an artifact and a secondary skill,
	/// none of which a player sees, and primary skills and mana, which a player sees
	void setUpBattle()
	{
		startGame();
		startBattle();
		battle()->stacks.clear();
		ourUnit = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 5), 10);
		enemyUnit = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 5), 10);

		teachSpell(defenderSideHero, SpellID::SLOW);
		ArtifactID axe = ArtifactID::NONE;
		for(const auto & artifact : LIBRARY->arth->getObjects())
			if(artifact->getJsonKey() == "core:centaurAxe")
				axe = artifact->getId();
		ASSERT_NE(axe, ArtifactID::NONE);
		giveArtifact(defenderSideHero, axe, ArtifactPosition::RIGHT_HAND);
		defenderSideHero->setSecSkillLevel(SecondarySkill::OFFENCE, 3, ChangeValueMode::ABSOLUTE);
		defenderSideHero->setPrimarySkill(PrimarySkill::ATTACK, 4, ChangeValueMode::ABSOLUTE);
		defenderSideHero->mana = 17;
		ASSERT_TRUE(defenderSideHero->hasSpellbook());
		ASSERT_NE(defenderSideHero->getArt(ArtifactPosition::RIGHT_HAND), nullptr);
		ASSERT_EQ(defenderSideHero->getSecSkillLevel(SecondarySkill::OFFENCE), 3);

		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = AIFactory::createBattleAI("MCTSBattleAI");
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
		ASSERT_NE(mcts, nullptr);
	}
};

TEST_F(EnemyHeroVisibilityTest, ModelHidesEnemyHero)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const auto view = callback->getBattle(BattleID(0));
	const battle::Unit * enemyInModel = hb->battleGetUnitByID(enemyUnit->unitId());
	ASSERT_NE(enemyInModel, nullptr);

	EXPECT_EQ(hb->getSideHero(BattleSide::DEFENDER), nullptr) << visibilityRule << "Leak: HypotheticBattle::getSideHero.";
	EXPECT_EQ(hb->getBattle()->getSideHero(BattleSide::DEFENDER), nullptr) << visibilityRule << "Leak: HypotheticBattle::getBattle()->getSideHero.";
	EXPECT_EQ(hb->getSideArmy(BattleSide::DEFENDER), nullptr) << visibilityRule << "Leak: HypotheticBattle::getSideArmy.";
	EXPECT_EQ(hb->getBattle()->getSideArmy(BattleSide::DEFENDER), nullptr) << visibilityRule << "Leak: HypotheticBattle::getBattle()->getSideArmy.";
	EXPECT_EQ(hb->battleGetOwnerHero(enemyInModel), nullptr) << visibilityRule << "Leak: HypotheticBattle::battleGetOwnerHero for an enemy unit.";
	EXPECT_EQ(view->battleGetOwnerHero(enemyUnit), nullptr) << visibilityRule << "Leak: CPlayerBattleCallback::battleGetOwnerHero for an enemy unit.";
	EXPECT_ANY_THROW(hb->battleGetFightingHero(BattleSide::DEFENDER)) << visibilityRule << "Leak: HypotheticBattle::battleGetFightingHero.";
	EXPECT_ANY_THROW(hb->battleGetArmyObject(BattleSide::DEFENDER)) << visibilityRule << "Leak: HypotheticBattle::battleGetArmyObject.";
}

TEST_F(EnemyHeroVisibilityTest, ModelKeepsWhatPlayerSees)
{
	ASSERT_NO_FATAL_FAILURE(setUpBattle());
	const auto hb = mcts->modelBattle(BattleID(0));
	const char * const visibleRule = "What a player sees in the battle window stays available to the AI: whether the enemy has a hero, "
		"its primary skills and mana, the units and their bonuses, and our own hero in full. ";

	EXPECT_TRUE(hb->battleHasHero(BattleSide::DEFENDER)) << visibleRule << "battleHasHero for the enemy side.";
	const InfoAboutHero info = hb->battleGetHeroInfo(BattleSide::DEFENDER);
	ASSERT_TRUE(info.details.has_value()) << visibleRule << "battleGetHeroInfo for the enemy side has no details.";
	EXPECT_EQ(info.details->primskills.at(static_cast<int>(PrimarySkill::ATTACK)), defenderSideHero->getPrimSkillLevel(PrimarySkill::ATTACK)) << visibleRule;
	EXPECT_EQ(info.details->mana, defenderSideHero->mana) << visibleRule;
	EXPECT_EQ(hb->getHeroMana(BattleSide::DEFENDER), defenderSideHero->mana) << visibleRule;

	const battle::Unit * enemyInModel = hb->battleGetUnitByID(enemyUnit->unitId());
	ASSERT_NE(enemyInModel, nullptr);
	EXPECT_EQ(enemyInModel->getAttack(false), enemyUnit->getAttack(false)) << visibleRule << "The enemy unit's attack, with the hero's bonuses.";

	EXPECT_EQ(hb->getSideHero(BattleSide::ATTACKER), attackerSideHero) << visibleRule;
	EXPECT_EQ(hb->getSideArmy(BattleSide::ATTACKER), attackerSideHero) << visibleRule;
	EXPECT_EQ(hb->battleGetOwnerHero(hb->battleGetUnitByID(ourUnit->unitId())), attackerSideHero) << visibleRule;
}

}

#endif
