/*
 * WarMachineModelTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * War machines in the search model of the battle (MCTSBattleAI's own HypotheticBattle, AI/MCTSBattleAI/model) against
 * the real server. A machine that its hero does not control (no Artillery, First Aid or Ballistics) acts on its
 * own on the server: a ballista shoots the target of the tower rule, a first aid tent heals the most wounded unit.
 * The model has to play the same turn by itself, and leave a machine its own hero controls to the player.
 * The ammo cart keeps the shots of its side's shooters, as long as it stands. A machine its hero controls is the
 * AI's to play: the search shoots with a ballista under Artillery and picks the unit a tent under First Aid heals.
 *
 * Each case plays the unit whose turn comes right before the machine's: the model first (it reads through to the
 * live battle), then the server, and compares which units lost or got back health and whose turn comes next.
 *
 * Needs the test data of the upstream CI (vcmi-test-data heroes3.7z), as the server battle tests do.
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
#include "lib/callback/GameRandomizer.h"
#include "lib/battle/BattleAction.h"
#include "lib/battle/BattleInfo.h"
#include "lib/battle/CPlayerBattleCallback.h"
#include "lib/bonuses/Bonus.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/CStack.h"
#include "server/CGameHandler.h"
#include "server/activities/ActivityProcessor.h"
#include "server/activities/BattleActivities.h"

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

using Health = std::map<uint32_t, int64_t>;
}

class WarMachineModelTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;
	std::ostream & out = std::cout;

	/// The battle with the heroes' war machines only, then `armies` adds the units of each side; morale and luck
	/// are taken out so that no turn depends on a roll the model and the server make apart
	void setUp(const std::function<void()> & machines, const std::function<void()> & armies)
	{
		startGame();
		gameHandler->randomizer->setSeed(1);
		machines();
		startBattle();
		auto & stacks = battle()->stacks;
		stacks.erase(std::remove_if(stacks.begin(), stacks.end(), [](const auto & st) { return st->unitType()->warMachine == ArtifactID::NONE; }), stacks.end());
		armies();
		for(const auto & st : stacks)
		{
			if(const int morale = st->moraleVal())
				st->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::MORALE, BonusSource::OTHER, -morale, BonusSourceID()));
			if(const int luck = st->luckVal())
				st->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::LUCK, BonusSource::OTHER, -luck, BonusSourceID()));
		}

		callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
		callback->onBattleStarted(battle());
		ai = AIFactory::createBattleAI("MCTSBattleAI");
		ai->initBattleInterface(gameHandler, callback);
		ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
		mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
		ASSERT_NE(mcts, nullptr);
		gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
		beginCombat();
	}

	const CStack * machine(CreatureID creature, BattleSide side) const
	{
		for(const auto & st : battle()->stacks)
			if(st->creatureId() == creature && st->unitSide() == side)
				return st.get();
		return nullptr;
	}

	Health health() const
	{
		Health result;
		for(const auto & st : battle()->stacks)
			result[st->unitId()] = st->alive() ? st->getAvailableHealth() : 0;
		return result;
	}

	/// Units whose health went down (-1) or up (+1)
	static std::map<uint32_t, int> changes(const Health & before, const Health & after)
	{
		std::map<uint32_t, int> result;
		for(const auto & [id, value] : after)
		{
			const auto old = before.find(id);
			if(old != before.end() && old->second != value)
				result[id] = value < old->second ? -1 : 1;
		}
		return result;
	}

	static std::string text(const std::map<uint32_t, int> & changed)
	{
		std::string result;
		for(const auto & [id, sign] : changed)
			result += " " + std::to_string(id) + (sign < 0 ? "-" : "+");
		return result.empty() ? " none" : result;
	}

	/// Every unit defends until the next turn after the active unit's is the machine's
	bool reachTurnBefore(const CStack * target)
	{
		for(int guard = 0; guard < 30; ++guard)
		{
			const auto * active = battle()->battleActiveUnit();
			if(!active)
				return false;
			std::vector<battle::Units> queue;
			callback->getBattle(BattleID(0))->battleGetTurnOrder(queue, 3, 0);
			std::vector<const battle::Unit *> order;
			for(const auto & turn : queue)
				order.insert(order.end(), turn.begin(), turn.end());
			if(!order.empty() && order.front()->unitId() == target->unitId())
				return false; // the machine's turn came already
			if(!order.empty() && order.front()->unitId() != target->unitId() && order.size() > 1 && order[0]->unitId() == active->unitId() && order[1]->unitId() == target->unitId())
				return true;
			if(!act(BattleAction::makeDefend(active)))
				return false;
		}
		return false;
	}

	/// The active unit defends, the model and then the server play what follows; returns the server's changes
	void compareNextTurns(const CStack * target, const std::string & label)
	{
		ASSERT_TRUE(reachTurnBefore(target)) << label << ": the machine's turn does not follow another unit's";
		const auto * active = battle()->battleActiveUnit();
		MCTSAction defend;
		defend.kind = MCTSAction::Kind::DEFEND;
		defend.unitId = active->unitId();
		const auto before = health();
		const auto predictions = mcts->sampleOutcomes(BattleID(0), defend, 8, 1);

		ASSERT_TRUE(act(BattleAction::makeDefend(active)));
		const auto serverChanges = changes(before, health());
		const auto * serverNext = battle()->battleActiveUnit();
		const int32_t serverNextId = serverNext ? static_cast<int32_t>(serverNext->unitId()) : -1;
		out << label << " server changed" << text(serverChanges) << " next=" << serverNextId << std::endl;

		for(const auto & p : predictions)
		{
			Health modelHealth;
			for(const auto & [id, unit] : p.units)
				modelHealth[id] = unit.second;
			const auto modelChanges = changes(before, modelHealth);
			out << label << " model changed" << text(modelChanges) << " next=" << p.nextActiveUnit << std::endl;
			EXPECT_EQ(modelChanges, serverChanges) << label;
			EXPECT_EQ(p.nextActiveUnit, serverNextId) << label;
		}
	}
};

/// Our ballista without Artillery: the server shoots by the tower rule, the model plays the same shot by itself
TEST_F(WarMachineModelTest, OwnBallistaWithoutArtilleryShootsLikeTheServer)
{
	setUp([&] { giveArtifact(attackerSideHero, ArtifactID(ArtifactID::BALLISTA), ArtifactPosition::MACH1); }, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:archer"), BattleHex(14, 8), 20);
	});
	compareNextTurns(machine(CreatureID::BALLISTA, BattleSide::ATTACKER), "OWN_BALLISTA");
}

/// The enemy's ballista: its hero's skills are hidden, but without Artillery it acts on its own on the server too
TEST_F(WarMachineModelTest, EnemyBallistaShootsLikeTheServer)
{
	setUp([&] { giveArtifact(defenderSideHero, ArtifactID(ArtifactID::BALLISTA), ArtifactPosition::MACH1); }, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::ATTACKER, creatureByName("core:archer"), BattleHex(2, 8), 20);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
	});
	compareNextTurns(machine(CreatureID::BALLISTA, BattleSide::DEFENDER), "ENEMY_BALLISTA");
}

/// Our ballista with Artillery: the server gives the turn to the player, so does the model
TEST_F(WarMachineModelTest, OwnBallistaWithArtilleryWaitsForThePlayer)
{
	setUp([&]
	{
		giveArtifact(attackerSideHero, ArtifactID(ArtifactID::BALLISTA), ArtifactPosition::MACH1);
		attackerSideHero->setSecSkillLevel(SecondarySkill(SecondarySkill::ARTILLERY), 1, ChangeValueMode::ABSOLUTE);
	}, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
	});
	const auto * ballista = machine(CreatureID::BALLISTA, BattleSide::ATTACKER);
	compareNextTurns(ballista, "ARTILLERY_BALLISTA");
	ASSERT_NE(battle()->battleActiveUnit(), nullptr);
	EXPECT_EQ(battle()->battleActiveUnit()->unitId(), ballista->unitId());
}

/// Our first aid tent without First Aid heals the most wounded of our units, on the server and in the model
TEST_F(WarMachineModelTest, OwnTentWithoutFirstAidHealsTheMostWounded)
{
	setUp([&] { giveArtifact(attackerSideHero, ArtifactID(ArtifactID::FIRST_AID_TENT), ArtifactPosition::MACH3); }, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::ATTACKER, creatureByName("core:griffin"), BattleHex(2, 6), 8);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
	});
	// the griffins lose most of their top creature, the pikemen less
	for(const auto & st : battle()->stacks)
	{
		if(st->creatureId() == creatureByName("core:griffin"))
			injure(st.get(), 20);
		if(st->creatureId() == creatureByName("core:pikeman") && st->unitSide() == BattleSide::ATTACKER)
			injure(st.get(), 5);
	}
	compareNextTurns(machine(CreatureID::FIRST_AID_TENT, BattleSide::ATTACKER), "OWN_TENT");
}

/// The enemy's tent: hidden skills, and without First Aid it heals on its own on the server too
TEST_F(WarMachineModelTest, EnemyTentHealsTheMostWounded)
{
	setUp([&] { giveArtifact(defenderSideHero, ArtifactID(ArtifactID::FIRST_AID_TENT), ArtifactPosition::MACH3); }, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:griffin"), BattleHex(14, 6), 8);
	});
	for(const auto & st : battle()->stacks)
		if(st->creatureId() == creatureByName("core:griffin"))
			injure(st.get(), 20);
	compareNextTurns(machine(CreatureID::FIRST_AID_TENT, BattleSide::DEFENDER), "ENEMY_TENT");
}

/// A ballista under Artillery: its turn goes to the player, who shoots. The same shot on the server and in the model
/// has to leave every unit with the same count and health and give the turn to the same unit. The ballista's damage
/// range is narrowed to one value, so that the damage roll can't differ; at expert Artillery the extra damage always
/// comes (chance 100%) and the ballista shoots twice, so the shot is the same every time. At basic and advanced the
/// extra damage is a roll (50% and 75%) for each shot: the server's outcome has to be one of the model's, and the
/// model has no other outcomes than those rolls give.
class ControlledBallistaTest : public WarMachineModelTest, public ::testing::WithParamInterface<int>
{
};

TEST_P(ControlledBallistaTest, ShotAsOnServer)
{
	const int artillery = GetParam();
	setUp([&]
	{
		giveArtifact(attackerSideHero, ArtifactID(ArtifactID::BALLISTA), ArtifactPosition::MACH1);
		attackerSideHero->setSecSkillLevel(SecondarySkill(SecondarySkill::ARTILLERY), artillery, ChangeValueMode::ABSOLUTE);
	}, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
		addStack(BattleSide::DEFENDER, creatureByName("core:archer"), BattleHex(14, 8), 20);
	});
	const auto * ballista = machine(CreatureID::BALLISTA, BattleSide::ATTACKER);
	ASSERT_NE(ballista, nullptr);
	const CStack * target = nullptr;
	for(const auto & st : battle()->stacks)
		if(st->creatureId() == creatureByName("core:pikeman") && st->unitSide() == BattleSide::DEFENDER)
			target = st.get();
	ASSERT_NE(target, nullptr);

	const int spread = ballista->getMaxDamage(true) - ballista->getMinDamage(true);
	if(spread > 0)
		const_cast<CStack *>(ballista)->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::CREATURE_DAMAGE, BonusSource::OTHER, spread, BonusSourceID(), BonusSubtypeID(BonusCustomSubtype::creatureDamageMin)));
	ASSERT_EQ(ballista->getMinDamage(true), ballista->getMaxDamage(true));

	ASSERT_TRUE(reachTurnBefore(ballista));
	ASSERT_TRUE(act(BattleAction::makeDefend(battle()->battleActiveUnit())));
	ASSERT_EQ(battle()->battleActiveUnit()->unitId(), ballista->unitId());

	MCTSAction shot;
	shot.kind = MCTSAction::Kind::ATTACK;
	shot.unitId = ballista->unitId();
	shot.targetId = target->unitId();
	shot.shooting = true;
	shot.defenderPos = target->getPosition();

	using Outcome = std::pair<std::map<uint32_t, std::pair<int, int64_t>>, int32_t>;
	auto show = [](const Outcome & o)
	{
		std::string result;
		for(const auto & [id, unit] : o.first)
			result += " " + std::to_string(id) + ":" + std::to_string(unit.first) + "/" + std::to_string(unit.second);
		return result + " next=" + std::to_string(o.second);
	};
	std::set<Outcome> modelOutcomes;
	for(const auto & p : mcts->sampleOutcomes(BattleID(0), shot, 64, 1))
	{
		ASSERT_TRUE(p.valid);
		modelOutcomes.insert({p.units, p.nextActiveUnit});
	}

	ASSERT_TRUE(act(mcts->toBattleAction(BattleID(0), ballista, shot)));
	Outcome server;
	for(const auto & st : battle()->stacks)
		server.first[st->unitId()] = {st->alive() ? st->getCount() : 0, st->alive() ? st->getAvailableHealth() : 0};
	server.second = battle()->battleActiveUnit() ? static_cast<int32_t>(battle()->battleActiveUnit()->unitId()) : -1;

	const std::string label = "CONTROLLED_BALLISTA artillery=" + std::to_string(artillery);
	out << label << " server" << show(server) << std::endl;
	for(const auto & o : modelOutcomes)
		out << label << " model" << show(o) << std::endl;
	EXPECT_TRUE(modelOutcomes.count(server)) << label << ": the server's outcome is not among the model's";
	// one roll per shot: basic shoots once (2 outcomes), advanced twice (3), expert never rolls
	EXPECT_LE(modelOutcomes.size(), artillery == 1 ? 2u : artillery == 2 ? 3u : 1u) << label;
}

INSTANTIATE_TEST_SUITE_P(ArtilleryLevels, ControlledBallistaTest, ::testing::Values(1, 2, 3));

/// A tent under First Aid: the AI picks the unit to heal. The model heals the chosen unit as the server does, and
/// the search heals rather than defend
TEST_F(WarMachineModelTest, ControlledTentHealsTheChosenUnit)
{
	setUp([&]
	{
		giveArtifact(attackerSideHero, ArtifactID(ArtifactID::FIRST_AID_TENT), ArtifactPosition::MACH3);
		attackerSideHero->setSecSkillLevel(SecondarySkill(SecondarySkill::FIRST_AID), 1, ChangeValueMode::ABSOLUTE);
	}, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
		addStack(BattleSide::ATTACKER, creatureByName("core:griffin"), BattleHex(2, 6), 8);
		addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
	});
	const CStack * griffins = nullptr;
	const CStack * pikemen = nullptr;
	for(const auto & st : battle()->stacks)
	{
		if(st->creatureId() == creatureByName("core:griffin"))
			griffins = st.get();
		if(st->creatureId() == creatureByName("core:pikeman") && st->unitSide() == BattleSide::ATTACKER)
			pikemen = st.get();
	}
	injure(griffins, 20);
	injure(pikemen, 5);
	const auto * tent = machine(CreatureID::FIRST_AID_TENT, BattleSide::ATTACKER);
	ASSERT_TRUE(reachTurnBefore(tent));
	ASSERT_TRUE(act(BattleAction::makeDefend(battle()->battleActiveUnit())));
	ASSERT_EQ(battle()->battleActiveUnit()->unitId(), tent->unitId());

	// both wounded units are choices
	const auto actions = mcts->currentActions(BattleID(0), tent);
	for(const auto * st : {griffins, pikemen})
		EXPECT_TRUE(std::ranges::any_of(actions, [st](const MCTSAction & a) { return a.kind == MCTSAction::Kind::HEAL && a.targetId == st->unitId(); }));

	ai->activeStack(BattleID(0), tent);
	ASSERT_FALSE(mcts->decisions.empty());
	out << "CONTROLLED_TENT chose " << mcts->decisions.back().chosen << std::endl;
	EXPECT_EQ(mcts->decisions.back().chosen.rfind("heal ", 0), 0u);

	// the less wounded pikemen, healed in the model and on the server
	MCTSAction heal;
	heal.kind = MCTSAction::Kind::HEAL;
	heal.unitId = tent->unitId();
	heal.targetId = pikemen->unitId();
	const auto before = health();
	const auto predictions = mcts->sampleOutcomes(BattleID(0), heal, 8, 1);
	ASSERT_TRUE(act(BattleAction::makeHeal(tent, pikemen)));
	const auto serverChanges = changes(before, health());
	out << "CONTROLLED_TENT server changed" << text(serverChanges) << std::endl;
	EXPECT_EQ(serverChanges, (std::map<uint32_t, int>{{pikemen->unitId(), 1}}));
	for(const auto & p : predictions)
	{
		Health modelHealth;
		for(const auto & [id, unit] : p.units)
			modelHealth[id] = unit.second;
		EXPECT_EQ(changes(before, modelHealth), serverChanges);
		EXPECT_EQ(p.nextActiveUnit, battle()->battleActiveUnit() ? static_cast<int32_t>(battle()->battleActiveUnit()->unitId()) : -1);
	}
}

/// The ammo cart: while it stands, our shooters keep their shots in the model as on the server; once it is
/// destroyed, they don't. Without a cart they never did.
TEST_F(WarMachineModelTest, AmmoCartKeepsShots)
{
	setUp([&] { giveArtifact(attackerSideHero, ArtifactID(ArtifactID::AMMO_CART), ArtifactPosition::MACH2); }, [&]
	{
		addStack(BattleSide::ATTACKER, creatureByName("core:archer"), BattleHex(2, 3), 20);
		addStack(BattleSide::DEFENDER, creatureByName("core:archer"), BattleHex(14, 3), 20);
	});
	const CStack * ours = nullptr;
	const CStack * theirs = nullptr;
	for(const auto & st : battle()->stacks)
		if(st->creatureId() == creatureByName("core:archer"))
			(st->unitSide() == BattleSide::ATTACKER ? ours : theirs) = st.get();
	ASSERT_NE(ours, nullptr);
	ASSERT_NE(theirs, nullptr);
	const auto * cart = machine(CreatureID::AMMO_CART, BattleSide::ATTACKER);
	ASSERT_NE(cart, nullptr);

	auto check = [&](const std::string & label)
	{
		auto hb = mcts->modelBattle(BattleID(0));
		for(const auto * st : {ours, theirs})
		{
			out << label << " unit " << st->unitId() << " server=" << st->unitHasAmmoCart(st) << " model=" << hb->unitHasAmmoCart(st) << std::endl;
			EXPECT_EQ(hb->unitHasAmmoCart(st), st->unitHasAmmoCart(st)) << label;
		}
		// a shot in the model: the shots are kept exactly when the cart works
		auto shooter = hb->getForUpdate(ours->unitId());
		const int32_t shotsBefore = shooter->shots.available();
		shooter->afterAttack(true, false);
		EXPECT_EQ(shooter->shots.available(), ours->unitHasAmmoCart(ours) ? shotsBefore : shotsBefore - 1) << label;
	};
	check("CART_STANDING");

	injure(cart, cart->getAvailableHealth());
	ASSERT_FALSE(cart->alive());
	check("CART_DESTROYED");
}
}
#endif
