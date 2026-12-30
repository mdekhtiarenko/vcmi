/*
 * MCTSActionsTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * The actions MCTSBattleAI's tree tries for a unit (VCMI_MCTS_ACTIONS "all"), against the real server:
 * every action the tree lists is one the server accepts, and the tree lists every move, attack, shot and
 * hero cast the server accepts. Units' own spells (archangel, pit lord, ogre mage, master genie, faerie
 * dragon) are cast in the model and on the server from the same position and the results compared.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#include "../server/battles/BattleTestFixture.h"

#ifdef ENABLE_MCTS_AI
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#include "AI/BattleModel/StackWithBonuses.h"
#include "AI/BattleModel/AttackPossibility.h"
#include "lib/callback/AIFactory.h"
#include "lib/callback/CBattleGameInterface.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/battle/BattleAction.h"
#include "lib/battle/CObstacleInstance.h"
#include "lib/battle/CPlayerBattleCallback.h"
#include "lib/battle/actions/BattleActionType.h"
#include "lib/bonuses/BonusList.h"
#include "lib/bonuses/BonusSelector.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/spells/CSpellHandler.h"
#include "lib/spells/ISpellMechanics.h"
#include "lib/spells/Problem.h"
#include "lib/GameLibrary.h"
#include "server/CGameHandler.h"
#include "server/activities/ActivityProcessor.h"
#include "server/activities/BattleActivities.h"

namespace test
{

// the search runs on our own battle model (AI/BattleModel)
using BattleModel::DamageCache;

namespace
{
class SilentClient : public IClient
{
public:
	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override { return std::nullopt; }
	int sendRequest(const CPackForServer &, PlayerColor, bool) override { return 0; }
};

/// What a cast left on a unit, to compare the model with the server
struct UnitOutcome
{
	bool alive = false;
	int count = 0;
	int64_t health = 0;
	size_t spellEffects = 0;
	bool canCast = false;
};

std::map<uint32_t, UnitOutcome> outcomes(const CBattleInfoCallback & battle)
{
	std::map<uint32_t, UnitOutcome> result;
	for(const auto * u : battle.battleGetUnitsIf([](const battle::Unit * x) { return !x->isGhost(); }))
	{
		UnitOutcome o;
		o.alive = u->alive();
		o.count = u->alive() ? u->getCount() : 0;
		o.health = u->alive() ? u->getAvailableHealth() : 0;
		o.spellEffects = u->getBonuses(Selector::sourceTypeSel(BonusSource::SPELL_EFFECT))->size();
		o.canCast = u->alive() && u->canCast();
		result[u->unitId()] = o;
	}
	return result;
}
}

class MCTSActionsTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;

	/// VCMI_MCTS_ACTIONS as it was before the test, put back afterwards so that later tests in the same run see it
	std::optional<std::string> savedActions;

	void SetUp() override
	{
		BattleTestFixture::SetUp();
		if(const char * value = std::getenv("VCMI_MCTS_ACTIONS"))
			savedActions = value;
		setenv("VCMI_MCTS_ACTIONS", "all", 1);
	}

	void TearDown() override
	{
		if(savedActions)
			setenv("VCMI_MCTS_ACTIONS", savedActions->c_str(), 1);
		else
			unsetenv("VCMI_MCTS_ACTIONS");
		BattleTestFixture::TearDown();
	}

	/// The AI of the attacker, started on the battle as the game starts it, and the first round begun
	void startAI()
	{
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

	/// Whether the server takes the action, without making it; the reason when it doesn't
	bool serverAccepts(const BattleAction & action, std::string & why) const
	{
		const auto * type = BattleActionType::find(action);
		if(!type)
		{
			why = "no action type";
			return false;
		}
		spells::detail::ProblemImpl problem;
		if(type->validate(*gameState(), *battle(), action, problem))
			return true;
		std::vector<std::string> texts;
		problem.getAll(texts);
		for(const auto & t : texts)
			why += t + "; ";
		return false;
	}

	CStack * stackOf(const std::string & creature, BattleSide side) const
	{
		for(const auto & st : battle()->stacks)
			if(st->unitSide() == side && st->creatureId() == creatureByName(creature))
				return st.get();
		return nullptr;
	}
};

/// Every action of the tree is legal on the server, and the tree has every move, melee attack, shot and hero cast
/// (on a unit, a wall's hex, or both destinations of a teleport) that the server takes
TEST_F(MCTSActionsTest, TreeHasEveryLegalActionAndNothingElse)
{
	startGame();
	startBattle();
	battle()->stacks.clear();
	struct Slot { const char * creature; int y; int count; };
	for(const auto & slot : std::vector<Slot>{{"core:archer", 2, 20}, {"core:griffin", 5, 8}, {"core:swordsman", 8, 6}, {"core:pikeman", 10, 25}})
	{
		addStack(BattleSide::ATTACKER, creatureByName(slot.creature), BattleHex(2, slot.y), slot.count);
		addStack(BattleSide::DEFENDER, creatureByName(slot.creature), BattleHex(14, slot.y), slot.count);
	}
	// a corpse for resurrection, animate dead and sacrifice
	CStack * fallen = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(4, 7), 5);

	const std::vector<std::string> spellNames = {"magicArrow", "fireball", "frostRing", "chainLightning", "bless", "slow", "cure", "teleport", "forceField", "fireWall", "removeObstacle", "resurrection", "animateDead", "sacrifice", "quicksand", "landMine"};
	for(const auto & name : spellNames)
		teachSpell(attackerSideHero, spellByName(name));
	setMagicMastery(attackerSideHero, 3);
	attackerSideHero->mana = 999;

	startAI();
	injure(fallen, fallen->getAvailableHealth());
	injure(stackOf("core:archer", BattleSide::ATTACKER), 5); // something for cure to heal
	addForceField(BattleHex(8, 5));

	std::map<std::string, int> kinds;
	for(const char * creature : {"core:griffin", "core:archer", "core:pikeman"})
	{
		CStack * unit = stackOf(creature, BattleSide::ATTACKER);
		ASSERT_NE(unit, nullptr);
		battle()->activeStack = unit->unitId();
		const auto actions = mcts->treeActions(BattleID(0), unit);

		std::set<BattleHex> moves;
		std::set<std::pair<uint32_t, BattleHex>> melee;
		std::set<uint32_t> shots;
		std::map<SpellID, int> casts;
		for(const auto & a : actions)
		{
			const BattleAction ba = mcts->toBattleAction(BattleID(0), unit, a);
			std::string why;
			EXPECT_TRUE(serverAccepts(ba, why)) << creature << ": " << a.toString() << " rejected: " << why;
			switch(a.kind)
			{
			case MCTSAction::Kind::MOVE: moves.insert(a.from); kinds["move"]++; break;
			case MCTSAction::Kind::ATTACK:
				if(a.shooting)
					shots.insert(a.targetId);
				else
					melee.emplace(a.targetId, a.from);
				kinds[a.shooting ? "shot" : "melee"]++;
				break;
			case MCTSAction::Kind::HERO_SPELL: casts[a.spell]++; kinds["hero spell"]++; break;
			default: kinds["other"]++; break;
			}
		}

		// moves and attacks: as the server's reachable hexes and attack checks give them
		const auto view = callback->getBattle(BattleID(0));
		std::set<BattleHex> reachable;
		for(const auto & hex : battle()->battleGetAvailableHexes(unit, false))
			if(hex != unit->getPosition())
				reachable.insert(hex);
		EXPECT_EQ(moves, reachable) << creature;
		auto fromHexes = reachable;
		fromHexes.insert(unit->getPosition());
		for(const auto * enemy : battle()->battleGetUnitsIf([](const battle::Unit * u) { return u->alive() && u->unitSide() == BattleSide::DEFENDER; }))
		{
			if(battle()->battleCanShoot(unit, enemy->getPosition()))
			{
				EXPECT_TRUE(shots.count(enemy->unitId())) << creature << " doesn't shoot at " << enemy->unitId();
				continue;
			}
			for(const auto & hex : fromHexes)
				if(battle()->isMeleeAttackPossible(unit, enemy, hex))
					EXPECT_TRUE(melee.count({enemy->unitId(), hex})) << creature << " doesn't attack " << enemy->unitId() << " from " << hex.toInt();
		}

		// hero casts at one unit, at an obstacle's hex, at a wall's hex and teleports: as many as the server takes
		const auto heroCasts = [&](const std::string & name, const std::vector<std::vector<battle::Destination>> & targets, bool someLegal = true)
		{
			const CSpell * spell = spellByName(name).toSpell();
			const spells::BattleCast cast(battle(), attackerSideHero, spells::Mode::HERO, spell);
			const auto types = spell->battleMechanics(&cast)->getTargetTypes();
			std::string why;
			int legal = 0;
			if(types.empty() || types.front() == spells::AimType::NOTHING)
			{
				// a spell without a target (mass spells at expert): one cast however many units it hits
				legal = serverAccepts(BattleAction::makeHeroSpell(BattleSide::ATTACKER, {}, spellByName(name)), why) ? 1 : 0;
			}
			else
			{
				std::set<std::set<int>> obstacles; // the hexes of one obstacle count once in the tree
				for(const auto & target : targets)
				{
					if(!serverAccepts(BattleAction::makeHeroSpell(BattleSide::ATTACKER, target, spellByName(name)), why))
						continue;
					if(types.front() == spells::AimType::OBSTACLE)
					{
						std::set<int> ids;
						for(const auto & o : battle()->battleGetAllObstaclesOnPos(target.front().hexValue, false))
							ids.insert(o->uniqueID);
						if(!obstacles.insert(ids).second)
							continue;
					}
					legal++;
				}
			}
			EXPECT_EQ(casts[spellByName(name)], legal) << creature << ": casts of " << name;
			if(someLegal)
				EXPECT_GT(legal, 0) << name << ": " << why;
		};
		std::vector<std::vector<battle::Destination>> onUnits;
		std::vector<std::vector<battle::Destination>> onHexes;
		std::vector<std::vector<battle::Destination>> teleports;
		const auto everyUnit = battle()->battleGetUnitsIf([](const battle::Unit * u) { return !u->isGhost(); });
		for(const auto * u : everyUnit)
			onUnits.push_back({battle::Destination(u)});
		for(si16 i = 0; i < GameConstants::BFIELD_SIZE; ++i)
			if(BattleHex(i).isAvailable())
				onHexes.push_back({battle::Destination(BattleHex(i))});
		for(const auto * u : everyUnit)
			for(const auto & hex : onHexes)
				teleports.push_back({battle::Destination(u), hex.front()});
		for(const auto & name : {"magicArrow", "bless", "slow", "cure", "resurrection", "chainLightning"})
			heroCasts(name, onUnits);
		heroCasts("animateDead", onUnits, false); // the corpse is a living pikeman
		std::vector<std::vector<battle::Destination>> sacrifices;
		for(const auto * a : everyUnit)
			for(const auto * b : everyUnit)
				sacrifices.push_back({battle::Destination(a), battle::Destination(b)});
		heroCasts("sacrifice", sacrifices);
		for(const auto & name : {"forceField", "fireWall"})
			heroCasts(name, onHexes);
		heroCasts("teleport", teleports);
		heroCasts("removeObstacle", onHexes);
	}

	for(const auto & [kind, n] : kinds)
		std::cout << "ACTIONS " << kind << " " << n << std::endl;
}

namespace
{
struct CreatureCase
{
	std::string name;
	std::string caster;
	int casterCount;
	bool needsCorpse; // a friendly stack killed before the cast
};
}

class MCTSCreatureSpellTest : public MCTSActionsTest, public ::testing::WithParamInterface<CreatureCase>
{
};

/// A unit's own spell: the tree has it, the server takes every cast the tree lists, and the cast the tree tries first
/// leaves the same armies in the model as on the server
TEST_P(MCTSCreatureSpellTest, CastInModelAndOnServer)
{
	const CreatureCase c = GetParam();
	startGame();
	startBattle();
	battle()->stacks.clear();
	CStack * caster = addStack(BattleSide::ATTACKER, creatureByName(c.caster), BattleHex(3, 5), c.casterCount);
	addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(3, 8), 25);
	CStack * fallen = c.needsCorpse ? addStack(BattleSide::ATTACKER, creatureByName("core:swordsman"), BattleHex(5, 10), 10) : nullptr;
	addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(13, 5), 25);
	addStack(BattleSide::DEFENDER, creatureByName("core:griffin"), BattleHex(13, 8), 8);
	startAI();
	if(fallen)
		injure(fallen, fallen->getAvailableHealth());
	battle()->activeStack = caster->unitId();

	const auto actions = mcts->treeActions(BattleID(0), caster);
	std::vector<MCTSAction> casts;
	for(const auto & a : actions)
	{
		if(a.kind != MCTSAction::Kind::CREATURE_SPELL)
			continue;
		casts.push_back(a);
		std::string why;
		EXPECT_TRUE(serverAccepts(mcts->toBattleAction(BattleID(0), caster, a), why)) << c.name << ": " << a.toString() << " rejected: " << why;
	}
	ASSERT_FALSE(casts.empty()) << c.name << ": the tree has no cast of the unit";
	std::cout << "CREATURE " << c.name << " casts=" << casts.size() << " first=\"" << casts.front().toString() << "\"" << std::endl;

	// the model first: it reads through to the live battle, so its outcome is taken before the server acts
	auto hb = mcts->modelBattle(BattleID(0));
	DamageCache cache;
	cache.buildDamageCache(hb, BattleSide::ATTACKER);
	CMCTSBattleAI::applyAction(hb, casts.front(), cache, MCTSChance());
	const auto model = outcomes(*hb);
	const bool modelCasterMovesAgain = hb->battleGetUnitByID(caster->unitId())->willMove();
	// the cast is paid from the unit's casts for the battle (CStack::spendMana), in the model as on the server
	const int32_t modelCastsLeft = hb->getForUpdate(caster->unitId())->casts.available();
	// the model's caster one round later: the server's caster has used its cast for the battle (archangel, pit lord)
	hb->getForUpdate(caster->unitId())->afterNewRound();
	const bool modelCanCastNextRound = hb->battleGetUnitByID(caster->unitId())->canCast();

	const std::set<uint32_t> before = [&]
	{
		std::set<uint32_t> ids;
		for(const auto & [id, o] : outcomes(*battle()))
			ids.insert(id);
		return ids;
	}();
	ASSERT_TRUE(act(mcts->toBattleAction(BattleID(0), caster, casts.front()))) << c.name;
	const auto server = outcomes(*battle());
	EXPECT_EQ(modelCastsLeft, caster->casts.available()) << c.name << ": casts left after the cast";

	int modelNew = 0;
	int serverNew = 0;
	for(const auto & [id, o] : server)
	{
		if(!before.count(id))
		{
			serverNew += o.count;
			continue;
		}
		ASSERT_TRUE(model.count(id)) << c.name << ": unit " << id;
		const auto & m = model.at(id);
		EXPECT_EQ(m.alive, o.alive) << c.name << ": unit " << id << " alive";
		EXPECT_EQ(m.count, o.count) << c.name << ": unit " << id << " count";
		EXPECT_EQ(m.health, o.health) << c.name << ": unit " << id << " health";
		EXPECT_EQ(m.spellEffects, o.spellEffects) << c.name << ": unit " << id << " spell effects";
	}
	for(const auto & [id, m] : model)
		if(!before.count(id))
			modelNew += m.count;
	EXPECT_EQ(modelNew, serverNew) << c.name << ": creatures that the cast brought into the battle";
	// the server may roll good morale for the caster, the model's chance here rolls none
	EXPECT_EQ(modelCasterMovesAgain, caster->willMove() && !caster->hadMorale) << c.name << ": whether the caster still acts this round";

	endRound();
	std::cout << "CREATURE " << c.name << " can cast next round: model=" << modelCanCastNextRound << " server=" << caster->canCast() << std::endl;
}

INSTANTIATE_TEST_SUITE_P(Casters, MCTSCreatureSpellTest, ::testing::Values(
	CreatureCase{"archangel", "core:archangel", 2, true},
	CreatureCase{"pitLord", "core:pitLord", 10, true},
	CreatureCase{"ogreMage", "core:ogreMage", 10, false},
	CreatureCase{"masterGenie", "core:masterGenie", 5, false},
	CreatureCase{"faerieDragon", "core:fairieDragon", 3, false}
), [](const ::testing::TestParamInfo<CreatureCase> & info) { return info.param.name; });

}
#endif
