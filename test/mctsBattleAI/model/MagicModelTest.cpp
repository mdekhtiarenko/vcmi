/*
 * MagicModelTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * Checks how the search model of the battle (MCTSBattleAI's own HypotheticBattle, AI/MCTSBattleAI/model)
 * handles hero spells, against the real server. Each case starts from the same position, the hero
 * casts one spell at one mastery, then every unit defends for a few rounds. The model plays the
 * same sequence first (HypotheticBattle reads through to the live battle, so the model has to run
 * before the server changes it) and the two are compared after every action: each unit's count,
 * health, position, turn state, attack, defence, damage, speed, morale, luck, temporary bonuses
 * and reachable hexes; the obstacles; the turn order; whether the hero may cast again.
 * Differences are printed; the test fails only when the setup itself breaks.
 *
 * Needs the stub data with spell levels and schools: XDG_DATA_HOME=stubdata-magic.
 *
 * Env vars:
 *   VCMI_MAGIC_SPELLS   - comma separated spell identifiers to test (default: every hero combat spell)
 *   VCMI_MAGIC_ROUNDS   - rounds to play after the cast (default 3)
 *   VCMI_MAGIC_LEVELS   - masteries to test, e.g. "0,3" (default "0,1,2,3")
 *   VCMI_MAGIC_MODE     - "eval" (castEval, what BattleAI uses, default) or "cast" (full cast on the model)
 *   VCMI_DUEL_SEED      - battle RNG seed (default 1)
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
#include "lib/battle/CPlayerBattleCallback.h"
#include "lib/battle/CObstacleInstance.h"
#include "lib/battle/CUnitState.h"
#include "lib/bonuses/Bonus.h"
#include "lib/bonuses/BonusList.h"
#include "lib/bonuses/BonusSelector.h"
#include "lib/json/JsonNode.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/networkPacks/PacksForServer.h"
#include "lib/networkPacks/PacksForClientBattle.h"
#include "lib/networkPacks/SetStackEffect.h"
#include "lib/spells/CSpellHandler.h"
#include "lib/spells/ISpellMechanics.h"
#include "lib/GameLibrary.h"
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

std::string envOr(const char * name, const std::string & fallback)
{
	const char * value = std::getenv(name);
	return value && *value ? std::string(value) : fallback;
}

std::vector<std::string> splitList(const std::string & text)
{
	std::vector<std::string> result;
	std::stringstream ss(text);
	std::string item;
	while(std::getline(ss, item, ','))
		if(!item.empty())
			result.push_back(item);
	return result;
}

using Snapshot = std::map<std::string, std::string>;

/// A step of a spell target: a unit by id, or a hex
struct TargetStep
{
	int32_t unitId = -1;
	int16_t hex = -1;
};
}

class MagicModelTest : public BattleTestFixture
{
public:
	SilentClient client;
	std::shared_ptr<CBattleCallback> callback;
	std::shared_ptr<CBattleGameInterface> ai;
	CMCTSBattleAI * mcts = nullptr;
	std::vector<std::shared_ptr<CObstacleInstance>> initialObstacles;
	std::ostream & out = std::cout;

	int cases = 0, casesWithDiffs = 0, casesRejectedByServer = 0, casesWithoutTarget = 0, modelCrashes = 0;

	std::shared_ptr<CPlayerBattleCallback> serverView() const
	{
		return callback->getBattle(BattleID(0));
	}

	/// Mirrored Castle armies, neutral morale and luck so that no turn depends on a roll.
	/// scale multiplies every stack, for spells that would otherwise kill both armies and end the battle
	void resetArmies(int scale = 1)
	{
		battle()->stacks.clear();
		battle()->obstacles = initialObstacles;
		for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			battle()->getSide(side).castSpellsCount = 0;
			battle()->getSide(side).usedSpellsHistory.clear();
		}
		struct Slot { const char * creature; int y; int count; };
		const std::vector<Slot> army = {
			{"core:archer", 2, 20},
			{"core:griffin", 5, 8},
			{"core:swordsman", 8, 6},
			{"core:pikeman", 10, 25},
		};
		CStack * first = nullptr;
		for(const auto & slot : army)
		{
			for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
			{
				// as BattleInfo::addUnit does it, but with a garrison slot of its own like a real army has; units added
				// through BattleInfo::addUnit all share one slot, and then every tie in the turn queue depends on the order units are listed in
				CStackBasicDescriptor base(creatureByName(slot.creature), slot.count * scale);
				const uint32_t id = battle()->battleNextUnitId();
				auto created = std::make_unique<CStack>(&base, battle()->getSidePlayer(side), id, side, SlotID(static_cast<int>(&slot - army.data())));
				created->initialPosition = BattleHex(side == BattleSide::ATTACKER ? 2 : 14, slot.y);
				battle()->stacks.push_back(std::move(created));
				battle()->stacks.back()->localInit(battle());
				CStack * st = battle()->stacks.back().get();
				const int morale = st->moraleVal();
				if(morale != 0)
					st->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::MORALE, BonusSource::OTHER, -morale, BonusSourceID()));
				const int luck = st->luckVal();
				if(luck != 0)
					st->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::LUCK, BonusSource::OTHER, -luck, BonusSourceID()));
				if(!first && side == BattleSide::ATTACKER)
					first = st;
			}
		}
		pickStarter(first);
		for(auto * hero : {attackerSideHero, defenderSideHero})
			hero->mana = 999;
	}

	/// The first living attacking unit in the queue starts: a hero casts only on a turn of its own side,
	/// and the unit whose turn it is must be alive, as in a real battle
	void pickStarter(const battle::Unit * fallback)
	{
		std::vector<battle::Units> queue;
		serverView()->battleGetTurnOrder(queue, 20, 0);
		const battle::Unit * starter = fallback;
		if(!queue.empty())
			for(const auto * u : queue.front())
				if(u->unitSide() == BattleSide::ATTACKER && u->alive())
				{
					starter = u;
					break;
				}
		battle()->activeStack = starter->unitId();
	}

	static std::string bonusText(const Bonus & b)
	{
		std::string text = b.toJsonNode().toCompactString();
		std::replace_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\t'; }, ' ');
		return text;
	}

	Snapshot snapshot(const CBattleInfoCallback & cb, const std::set<uint32_t> & knownIds) const
	{
		Snapshot s;
		const auto units = cb.battleGetUnitsIf([](const battle::Unit *) { return true; });
		for(const auto * u : units)
		{
			// units that did not exist before the cast get other ids in the model; name them by what they are
			const std::string key = knownIds.count(u->unitId())
				? "unit" + std::to_string(u->unitId())
				: "new(" + u->creatureId().toEntity(LIBRARY)->getJsonKey() + "," + std::string(u->unitSide() == BattleSide::ATTACKER ? "L" : "R") + ")";
			auto state = u->acquireState();
			JsonNode saved = state->save();
			for(const auto & [field, value] : saved["state"].Struct())
			{
				JsonNode v = value;
				if(v.isStruct())
					v.Struct().erase("totalCache"); // a cached sum, filled in whenever someone asked for it
				if(field == "cloneID" && v.isNumber() && v.Integer() >= 0)
					v = JsonNode(knownIds.count(v.Integer()) ? std::to_string(v.Integer()) : std::string("new"));
				s[key + ".state." + field] = v.toCompactString();
			}
			s[key + ".alive"] = std::to_string(u->alive());
			s[key + ".count"] = std::to_string(u->getCount());
			s[key + ".health"] = std::to_string(u->getAvailableHealth());
			s[key + ".side"] = std::to_string(static_cast<int>(u->unitSide()));
			s[key + ".owner"] = std::to_string(u->unitOwner().getNum());
			s[key + ".effectiveOwner"] = std::to_string(cb.battleGetOwner(u).getNum());
			if(!u->alive())
				continue;
			s[key + ".attack"] = std::to_string(u->getAttack(false)) + "/" + std::to_string(u->getAttack(true));
			s[key + ".defence"] = std::to_string(u->getDefense(false)) + "/" + std::to_string(u->getDefense(true));
			// the same defence summed straight from the unit's bonuses, without any cache
			s[key + ".defenceFromBonuses"] = std::to_string(u->getAllBonuses(Selector::typeSubtype(BonusType::PRIMARY_SKILL, BonusSubtypeID(PrimarySkill::DEFENSE)), "")->totalValue());
			s[key + ".damage"] = std::to_string(u->getMinDamage(false)) + "-" + std::to_string(u->getMaxDamage(false));
			s[key + ".speed"] = std::to_string(u->getMovementRange(0));
			s[key + ".initiative"] = std::to_string(u->getInitiative(0));
			s[key + ".morale"] = std::to_string(u->moraleVal());
			s[key + ".luck"] = std::to_string(u->luckVal());
			s[key + ".canMove"] = std::to_string(u->canMove());
			s[key + ".canShoot"] = std::to_string(cb.battleCanShoot(u));
			s[key + ".canCast"] = std::to_string(u->canCast());
			s[key + ".retaliate"] = std::to_string(u->ableToRetaliate());
			s[key + ".reachable"] = std::to_string(cb.battleGetAvailableHexes(u, true).size());

			std::vector<std::string> bonuses;
			auto list = u->getBonuses(Selector::all);
			for(const auto & b : *list)
				if(b->source == BonusSource::SPELL_EFFECT || b->duration != BonusDuration::PERMANENT)
					bonuses.push_back(bonusText(*b));
			std::sort(bonuses.begin(), bonuses.end());
			std::string joined;
			for(const auto & b : bonuses)
				joined += (joined.empty() ? "" : " ") + b;
			s[key + ".bonuses"] = joined;
		}

		std::vector<std::string> obstacles;
		for(const auto & o : cb.battleGetAllObstacles())
		{
			std::string text = "type" + std::to_string(static_cast<int>(o->obstacleType)) + "@" + std::to_string(o->pos.toInt());
			if(const auto * sco = dynamic_cast<const SpellCreatedObstacle *>(o.get()))
				text += " spell=" + std::to_string(sco->trigger.getNum()) + " turns=" + std::to_string(sco->turnsRemaining)
					+ " side=" + std::to_string(static_cast<int>(sco->casterSide)) + " hidden=" + std::to_string(sco->hidden)
					+ " level=" + std::to_string(sco->spellLevel) + " power=" + std::to_string(sco->casterSpellPower);
			std::string tiles;
			for(const auto & h : o->getAffectedTiles())
				tiles += (tiles.empty() ? "" : ",") + std::to_string(h.toInt());
			obstacles.push_back(text + " tiles=" + tiles);
		}
		std::sort(obstacles.begin(), obstacles.end());
		for(size_t i = 0; i < obstacles.size(); ++i)
			s["obstacle" + std::to_string(i)] = obstacles[i];
		s["obstacles"] = std::to_string(obstacles.size());

		std::vector<battle::Units> queue;
		cb.battleGetTurnOrder(queue, 40, 2);
		std::string order;
		for(const auto & turn : queue)
		{
			order += "|";
			for(const auto * u : turn)
				order += (knownIds.count(u->unitId()) ? std::to_string(u->unitId()) : "new") + " ";
		}
		s["turnOrder"] = order;
		const auto * active = cb.battleActiveUnit();
		s["active"] = active ? (knownIds.count(active->unitId()) ? std::to_string(active->unitId()) : "new") : "none";
		s["round"] = std::to_string(cb.battleGetRound());
		s["heroCastCount"] = std::to_string(cb.battleCastSpells(BattleSide::ATTACKER));
		s["heroCanCastAgain"] = std::to_string(cb.battleCanCastSpell(attackerSideHero, spells::Mode::HERO) == ESpellCastProblem::OK);
		s["heroMana"] = std::to_string(cb.battleGetHeroMana(attackerSideHero));
		return s;
	}

	/// Unit or hex candidates for one target step, in the order they are tried
	std::vector<TargetStep> candidates(const CBattleInfoCallback & cb, spells::AimType aim, const CSpell * spell) const
	{
		std::vector<TargetStep> result;
		const bool hostile = spell->isNegative() || spell->isDamage() || spell->isOffensive();
		const auto units = cb.battleGetUnitsIf([](const battle::Unit * u) { return u->alive() && u->isValidTarget(); });
		std::vector<const battle::Unit *> preferred;
		for(int pass = 0; pass < 2; ++pass)
			for(const char * name : {"core:griffin", "core:swordsman", "core:pikeman", "core:archer"})
				for(const auto * u : units)
					if((u->creatureId().toEntity(LIBRARY)->getJsonKey() == name || u->creatureId().toEntity(LIBRARY)->getJsonKey() == std::string(name).substr(5))
						&& ((u->unitSide() == BattleSide::DEFENDER) == (hostile == (pass == 0))))
						preferred.push_back(u);
		for(const auto * u : units)
			if(!vstd::contains(preferred, u))
				preferred.push_back(u);

		switch(aim)
		{
		case spells::AimType::CREATURE:
			for(const auto * u : preferred)
				result.push_back({static_cast<int32_t>(u->unitId()), -1});
			break;
		case spells::AimType::LOCATION:
		{
			std::vector<BattleHex> empty = {BattleHex(8, 5), BattleHex(8, 4), BattleHex(8, 6), BattleHex(7, 5), BattleHex(9, 5), BattleHex(8, 3), BattleHex(8, 7)};
			std::vector<BattleHex> occupied;
			for(const auto * u : preferred)
				occupied.push_back(u->getPosition());
			const bool onUnits = spell->isDamage() || spell->isOffensive();
			for(const auto & h : onUnits ? occupied : empty)
				result.push_back({-1, h.toInt()});
			for(const auto & h : onUnits ? empty : occupied)
				result.push_back({-1, h.toInt()});
			break;
		}
		case spells::AimType::OBSTACLE:
			for(const auto & o : cb.battleGetAllObstacles())
				result.push_back({-1, o->pos.toInt()});
			break;
		case spells::AimType::NOTHING:
			result.push_back({});
			break;
		}
		return result;
	}

	static battle::Target buildTarget(const CBattleInfoCallback & cb, const std::vector<TargetStep> & steps)
	{
		battle::Target target;
		for(const auto & step : steps)
		{
			if(step.unitId >= 0)
				target.emplace_back(cb.battleGetUnitByID(step.unitId));
			else if(step.hex >= 0)
				target.emplace_back(BattleHex(step.hex));
		}
		return target;
	}

	/// First target that the server would accept for the spell, tried in the order of candidates
	std::optional<std::vector<TargetStep>> chooseTarget(const CBattleInfoCallback & cb, const CSpell * spell) const
	{
		spells::BattleCast cast(&cb, attackerSideHero, spells::Mode::HERO, spell);
		auto m = spell->battleMechanics(&cast);
		const auto aims = m->getTargetTypes();
		if(aims.empty())
			return std::vector<TargetStep>{};

		std::vector<std::vector<TargetStep>> partial = {{}};
		for(const auto aim : aims)
		{
			std::vector<std::vector<TargetStep>> next;
			for(const auto & p : partial)
				for(const auto & c : candidates(cb, aim, spell))
				{
					auto q = p;
					q.push_back(c);
					next.push_back(q);
					if(next.size() > 400)
						break;
				}
			partial = std::move(next);
		}
		for(const auto & p : partial)
			if(m->canBeCastAt(buildTarget(cb, p)))
				return p;
		return std::nullopt;
	}

	/// What the server's defend action does to a unit (scripts/battleAction/defend.lua)
	static std::vector<Bonus> defendBonuses(const battle::Unit & unit)
	{
		auto bonus = [](BonusType type, BonusValueType valueType, int value, BonusSubtypeID subtype)
		{
			Bonus b(BonusDuration::STACK_GETS_TURN, type, BonusSource::OTHER, value, BonusSourceID(), subtype);
			b.valType = valueType;
			return b;
		};
		const int stanceValue = unit.valOfBonuses(BonusType::DEFENSIVE_STANCE);
		const Bonus stance = bonus(BonusType::PRIMARY_SKILL, BonusValueType::ADDITIVE_VALUE, stanceValue, BonusSubtypeID(PrimarySkill::DEFENSE));
		const Bonus percent = bonus(BonusType::PRIMARY_SKILL, BonusValueType::PERCENT_TO_ALL, 20, BonusSubtypeID(PrimarySkill::DEFENSE));

		auto defence = unit.getBonuses(Selector::typeSubtype(BonusType::PRIMARY_SKILL, BonusSubtypeID(PrimarySkill::DEFENSE)));
		BonusList with = *defence;
		with.push_back(std::make_shared<Bonus>(percent));
		with.push_back(std::make_shared<Bonus>(stance));
		const int gained = with.totalValue() - defence->totalValue();

		std::vector<Bonus> result;
		if(gained == 0)
			result = {bonus(BonusType::PRIMARY_SKILL, BonusValueType::ADDITIVE_VALUE, 1, BonusSubtypeID(PrimarySkill::DEFENSE)), stance};
		else
			result = {percent, stance};
		result.push_back(bonus(BonusType::UNIT_DEFENDING, BonusValueType::ADDITIVE_VALUE, 0, BonusSubtypeID()));
		return result;
	}

	static std::vector<std::string> diff(const Snapshot & server, const Snapshot & model)
	{
		std::vector<std::string> lines;
		for(const auto & [key, value] : server)
		{
			auto it = model.find(key);
			if(it == model.end())
				lines.push_back(key + ": server=" + value + " model=(missing)");
			else if(it->second != value)
				lines.push_back(key + ": server=" + value + " model=" + it->second);
		}
		for(const auto & [key, value] : model)
			if(!server.count(key))
				lines.push_back(key + ": server=(missing) model=" + value);
		return lines;
	}

	/// The hero casts a spell before the test and gets the cast back, so the tested spell still has its turn
	std::string precast(SpellID spellID, const battle::Target & target)
	{
		teachSpell(attackerSideHero, spellID);
		const bool ok = castAsHero(attackerSideHero, spellID, target);
		battle()->getSide(BattleSide::ATTACKER).castSpellsCount = 0;
		battle()->getSide(BattleSide::ATTACKER).usedSpellsHistory.clear();
		attackerSideHero->mana = 999;
		return std::string(" pre:") + spellID.toEntity(LIBRARY)->getJsonKey() + (ok ? "" : "(rejected)");
	}

	/// Takes health away from a unit as if it had been hit
	void hurt(uint32_t id, int64_t amount)
	{
		auto state = battle()->battleGetUnitByID(id)->acquireState();
		int64_t taken = amount;
		state->damage(taken);
		battle()->updateUnit(id, state->save(), -taken);
	}

	/// Some spells need something to work on: a spell effect to remove, a dead unit, an obstacle
	std::string prepare(const CSpell * spell)
	{
		const std::string key = spell->getJsonKey();
		std::string done;
		if(key == "core:dispel" || key == "core:cure")
		{
			// as if spells cast earlier were still working: weakness on our griffins, bless on their griffins
			// (the hero itself may not cast a bad spell on its own unit or a good one on an enemy)
			Bonus weak(BonusDuration::N_TURNS, BonusType::PRIMARY_SKILL, BonusSource::SPELL_EFFECT, -3, BonusSourceID(SpellID(SpellID::WEAKNESS)), BonusSubtypeID(PrimarySkill::ATTACK));
			weak.turnsRemain = 3;
			battle()->addUnitBonus(2, {weak});
			Bonus blessed(BonusDuration::N_TURNS, BonusType::ALWAYS_MAXIMUM_DAMAGE, BonusSource::SPELL_EFFECT, 0, BonusSourceID(SpellID(SpellID::BLESS)));
			blessed.turnsRemain = 3;
			battle()->addUnitBonus(3, {blessed});
			done += " pre:weakness-on-unit2,bless-on-unit3";
		}
		else if(key == "core:resurrection" || key == "core:animateDead" || key == "core:sacrifice"
			|| key == "vcmi-test:testAreaResurrection" || key == "vcmi-test:testMassResurrection")
		{
			// our griffins die and our swordsmen lose half of their health
			hurt(2, battle()->battleGetUnitByID(2)->getAvailableHealth());
			hurt(4, battle()->battleGetUnitByID(4)->getAvailableHealth() / 2);
			done += " pre:griffins-dead,swordsmen-half";
		}
		else if(key == "core:hypnotize")
		{
			// hypnotize works only on a unit with little health left (with HoMM3 numbers: at most 135 at spell power 5)
			hurt(3, battle()->battleGetUnitByID(3)->getAvailableHealth() - 100);
			done += " pre:unit3-100hp";
		}
		else if(key == "core:removeObstacle")
			done += precast(SpellID::FORCE_FIELD, battle::Target{battle::Destination(BattleHex(93))});
		return done;
	}

	void runCase(const CSpell * spell, int mastery, int rounds, bool fullCast)
	{
		// with HoMM3 numbers armageddon at spell power 5 deals up to 370 damage to every unit: both armies would die
		// and the battle would end, so the armies are doubled for it
		resetArmies(spell->getJsonKey() == "core:armageddon" ? 2 : 1);
		setMagicMastery(attackerSideHero, mastery);
		std::string prepared = prepare(spell);
		// prepare() may kill the unit whose turn it was; the turn then goes to a living one
		if(!battle()->battleGetUnitByID(battle()->activeStack)->alive())
		{
			pickStarter(nullptr);
			prepared += " starter:unit" + std::to_string(battle()->activeStack);
		}
		teachSpell(attackerSideHero, spell->getId());
		++cases;
		const std::string label = "CASE spell=" + spell->getJsonKey() + " level=" + std::to_string(spell->getLevel()) + " mastery=" + std::to_string(mastery) + prepared;

		std::set<uint32_t> knownIds;
		for(const auto & st : battle()->stacks)
			knownIds.insert(st->unitId());

		auto view = serverView();
		const auto targetSteps = chooseTarget(*view, spell);
		if(!targetSteps)
		{
			++casesWithoutTarget;
			out << label << " no-target" << std::endl;
			return;
		}
		std::string targetText;
		for(const auto & t : *targetSteps)
			targetText += t.unitId >= 0 ? " unit" + std::to_string(t.unitId) : (t.hex >= 0 ? " hex" + std::to_string(t.hex) : " none");

		// the model plays everything first: it reads through to the live battle
		std::vector<Snapshot> modelSnaps;
		std::string modelError;
		try
		{
			auto hb = mcts->modelBattle(BattleID(0));
			spells::BattleCast cast(hb.get(), attackerSideHero, spells::Mode::HERO, spell);
			if(fullCast)
				cast.cast(hb->getServerCallback(), buildTarget(*hb, *targetSteps));
			else
				cast.castEval(hb->getServerCallback(), buildTarget(*hb, *targetSteps));
			modelSnaps.push_back(snapshot(*hb, knownIds));
			// rounds are counted here from the turn queue, the same way on the model and on the server
			int roundsPassed = 0;
			for(int step = 0; step < 200 && !hb->battleIsFinished(); ++step)
			{
				const auto * active = hb->battleActiveUnit();
				if(!active || roundsPassed >= rounds)
					break;
				const uint32_t id = active->unitId();
				const BattleSide side = active->unitSide();
				hb->addUnitBonus(id, defendBonuses(*active));
				hb->getForUpdate(id)->setTurnStatus(battle::UnitTurnStatus::DEFENDED);
				// defend.lua ends with the obstacles under the unit (fire wall, quicksand)
				hb->triggerObstaclesUnder(id);
				std::vector<battle::Units> queue;
				hb->battleGetTurnOrder(queue, 1, 0, 0, side);
				if(!queue.empty() && queue.front().empty())
					++roundsPassed;
				CMCTSBattleAI::modelFinishTurn(hb, side);
				if(roundsPassed >= rounds)
					break;
				modelSnaps.push_back(snapshot(*hb, knownIds));
			}
		}
		catch(const std::exception & e)
		{
			modelError = e.what();
			++modelCrashes;
		}

		// then the server
		std::vector<Snapshot> serverSnaps;
		const bool accepted = castAsHero(attackerSideHero, spell->getId(), buildTarget(*view, *targetSteps));
		if(!accepted)
			++casesRejectedByServer;
		serverSnaps.push_back(snapshot(*view, knownIds));
		const int startRound = view->battleGetRound();
		for(size_t step = 1; step < 200; ++step)
		{
			if(!battleOngoing())
				break;
			const auto * active = battle()->battleActiveUnit();
			if(!active)
				break;
			if(!act(BattleAction::makeDefend(active)))
				break;
			if(!battleOngoing() || view->battleGetRound() >= startRound + rounds)
				break;
			serverSnaps.push_back(snapshot(*view, knownIds));
		}

		out << label << " target" << targetText << " server=" << (accepted ? "accepted" : "REJECTED")
			<< " model_steps=" << modelSnaps.size() << " server_steps=" << serverSnaps.size();
		if(!modelError.empty())
			out << " MODEL_EXCEPTION=" << modelError;
		out << std::endl;

		bool anyDiff = !modelError.empty() || !accepted;
		const size_t steps = std::min(modelSnaps.size(), serverSnaps.size());
		for(size_t i = 0; i < steps; ++i)
		{
			const auto lines = diff(serverSnaps[i], modelSnaps[i]);
			if(lines.empty())
				continue;
			anyDiff = true;
			out << "  step " << i << (i == 0 ? " (after cast)" : "") << ": " << lines.size() << " differences" << std::endl;
			int shown = 0;
			for(const auto & l : lines)
				if(shown++ < 25)
					out << "    " << l << std::endl;
			if(serverSnaps[i].at("active") != modelSnaps[i].at("active"))
			{
				out << "  turn order diverged, stopping" << std::endl;
				break;
			}
		}
		if(modelSnaps.size() != serverSnaps.size())
		{
			anyDiff = true;
			out << "  step count differs: model " << modelSnaps.size() << " server " << serverSnaps.size() << std::endl;
		}
		if(anyDiff)
			++casesWithDiffs;
		else
			out << "  identical" << std::endl;
	}

	bool battleOngoing() const { return !gameState()->currentBattles.empty(); }

	/// as BattleTestFixture::addObstacle, which the fixture keeps to itself
	void placeObstacle(SpellCreatedObstacle & obstacle)
	{
		obstacle.uniqueID = battle()->nextObstacleId();
		BattleObstaclesChanged pack;
		pack.battleID = BattleID(0);
		obstacle.toInfo(pack.change);
		gameHandler->sendAndApply(pack);
	}
};

TEST_F(MagicModelTest, HeroSpellsOnServerAndInModel)
{
	startGame();
	gameHandler->randomizer->setSeed(std::stoi(envOr("VCMI_DUEL_SEED", "1")));
	startBattle();
	initialObstacles = battle()->obstacles;
	battle()->stacks.clear();
	for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		addStack(side, creatureByName("core:pikeman"), BattleHex(side == BattleSide::ATTACKER ? 2 : 14, 10), 25);

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	attackerSideHero->setPrimarySkill(PrimarySkill::SPELL_POWER, 5, ChangeValueMode::ABSOLUTE);
	// the hero's attack and defence reach its units through the bonus tree; they show whether a new unit is part of the army
	attackerSideHero->setPrimarySkill(PrimarySkill::ATTACK, 3, ChangeValueMode::ABSOLUTE);
	attackerSideHero->setPrimarySkill(PrimarySkill::DEFENSE, 2, ChangeValueMode::ABSOLUTE);

	const int rounds = std::stoi(envOr("VCMI_MAGIC_ROUNDS", "3"));
	const bool fullCast = envOr("VCMI_MAGIC_MODE", "eval") == "cast";
	std::vector<int> masteries;
	for(const auto & m : splitList(envOr("VCMI_MAGIC_LEVELS", "0,1,2,3")))
		masteries.push_back(std::stoi(m));

	std::vector<const CSpell *> spells;
	const auto wanted = splitList(envOr("VCMI_MAGIC_SPELLS", ""));
	for(const auto & spell : LIBRARY->spellh->getObjects())
	{
		if(!spell->isCombat() || spell->isCreatureAbility() || spell->isSpecial())
			continue;
		if(!wanted.empty() && !vstd::contains(wanted, spell->getJsonKey()))
			continue;
		spells.push_back(spell);
	}
	out << "SPELLS " << spells.size() << std::endl;

	for(const auto * spell : spells)
		for(int mastery : masteries)
			runCase(spell, mastery, rounds, fullCast);

	out << "SUMMARY cases=" << cases << " with_differences=" << casesWithDiffs << " server_rejected=" << casesRejectedByServer
		<< " no_target=" << casesWithoutTarget << " model_exceptions=" << modelCrashes << std::endl;
}


/// Units walking through obstacles in the model and on the server. The model is our side's (the attacker's) view:
/// it does not know the defender's hidden quicksand, so its unit walks on, while the server stops it there.
/// Our own mine and fire wall are known, and must work in the model as on the server.
TEST_F(MagicModelTest, ObstaclesOnTheWay)
{
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	const auto * walker = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
	const auto * mineVictim = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 7), 25);
	const auto * fireVictim = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 9), 25);

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	auto describe = [](const CBattleInfoCallback & cb, uint32_t id)
	{
		const auto * u = cb.battleGetUnitByID(id);
		return "position=" + std::to_string(u->getPosition().toInt()) + " health=" + std::to_string(u->getAvailableHealth())
			+ " obstacles=" + std::to_string(cb.battleGetAllObstacles().size());
	};

	// the defender's hidden quicksand on the attacker's way
	addQuicksand(BattleHex(4, 3));
	{
		auto hb = mcts->modelBattle(BattleID(0));
		const bool completed = hb->moveUnitAlongPath(walker->unitId(), BattleHex(5, 3));
		out << "ENEMY_QUICKSAND model completed=" << completed << " " << describe(*hb, walker->unitId()) << std::endl;
		// the model does not know the quicksand, so its unit walks through
		EXPECT_TRUE(completed);
		EXPECT_EQ(hb->battleGetUnitByID(walker->unitId())->getPosition(), BattleHex(5, 3));
	}
	EXPECT_TRUE(move(walker, BattleHex(5, 3)));
	out << "ENEMY_QUICKSAND server " << describe(*serverView(), walker->unitId()) << std::endl;
	EXPECT_EQ(walker->getPosition(), BattleHex(4, 3));
	{
		auto hb = mcts->modelBattle(BattleID(0));
		out << "ENEMY_QUICKSAND model after the server revealed it: obstacles=" << hb->battleGetAllObstacles().size() << std::endl;
	}

	// our hidden mine on the defender's way
	SpellCreatedObstacle mine;
	mine.ID = SpellID(SpellID::LAND_MINE).getNum();
	mine.obstacleType = CObstacleInstance::SPELL_CREATED;
	mine.pos = BattleHex(12, 7);
	mine.customSize.insert(mine.pos);
	mine.casterSide = BattleSide::ATTACKER;
	mine.hidden = true;
	mine.passable = true;
	mine.trigger = spellByName("core:landMineTrigger");
	mine.removeOnTrigger = true;
	mine.casterSpellPower = 5;
	mine.spellLevel = 1;
	placeObstacle(mine);

	// our fire wall where the other defender stops
	SpellCreatedObstacle wall;
	wall.ID = SpellID(SpellID::FIRE_WALL).getNum();
	wall.obstacleType = CObstacleInstance::SPELL_CREATED;
	wall.pos = BattleHex(12, 9);
	wall.customSize.insert(wall.pos);
	wall.casterSide = BattleSide::ATTACKER;
	wall.passable = true;
	wall.trigger = spellByName("core:fireWallTrigger");
	wall.turnsRemaining = 2;
	wall.casterSpellPower = 5;
	wall.spellLevel = 1;
	placeObstacle(wall);

	std::string modelMine, modelFire;
	{
		auto hb = mcts->modelBattle(BattleID(0));
		const bool completed = hb->moveUnitAlongPath(mineVictim->unitId(), BattleHex(11, 7));
		modelMine = "completed=" + std::to_string(completed) + " " + describe(*hb, mineVictim->unitId());
		const bool reached = hb->moveUnitAlongPath(fireVictim->unitId(), BattleHex(12, 9));
		modelFire = "completed=" + std::to_string(reached) + " " + describe(*hb, fireVictim->unitId());
	}
	EXPECT_TRUE(move(mineVictim, BattleHex(11, 7)));
	const std::string serverMine = describe(*serverView(), mineVictim->unitId());
	EXPECT_TRUE(move(fireVictim, BattleHex(12, 9)));
	const std::string serverFire = describe(*serverView(), fireVictim->unitId());
	out << "OWN_MINE model " << modelMine << std::endl << "OWN_MINE server " << serverMine << std::endl;
	out << "OWN_FIRE_WALL model " << modelFire << std::endl << "OWN_FIRE_WALL server " << serverFire << std::endl;
	EXPECT_EQ(modelMine.substr(modelMine.find(' ') + 1), serverMine);
	EXPECT_EQ(modelFire.substr(modelFire.find(' ') + 1), serverFire);

	// the defender's fire wall where our unit stops: the model sees it, but not the enemy hero who cast it
	// (its secondary skills and artifacts are hidden), so the wall burns with the power it was cast with
	SpellCreatedObstacle enemyWall = wall;
	enemyWall.casterSide = BattleSide::DEFENDER;
	enemyWall.pos = BattleHex(6, 3);
	enemyWall.customSize.clear();
	enemyWall.customSize.insert(enemyWall.pos);
	placeObstacle(enemyWall);
	std::string modelEnemyFire;
	try
	{
		auto hb = mcts->modelBattle(BattleID(0));
		const bool reached = hb->moveUnitAlongPath(walker->unitId(), BattleHex(6, 3));
		modelEnemyFire = "completed=" + std::to_string(reached) + " " + describe(*hb, walker->unitId());
	}
	catch(const std::exception & e)
	{
		modelEnemyFire = std::string("exception ") + e.what();
	}
	EXPECT_TRUE(move(walker, BattleHex(6, 3)));
	const std::string serverEnemyFire = describe(*serverView(), walker->unitId());
	out << "ENEMY_FIRE_WALL model " << modelEnemyFire << std::endl << "ENEMY_FIRE_WALL server " << serverEnemyFire << std::endl;
	EXPECT_EQ(modelEnemyFire.substr(modelEnemyFire.find(' ') + 1), serverEnemyFire);
}

/// Fear of an enemy (an Azure Dragon's ability, here certain): the frightened unit loses its turn on the server,
/// and the model's turn loop (with chance rolls) passes it over the same way.
TEST_F(MagicModelTest, FearSkipsTurn)
{
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	const auto * ours = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
	// the second defender gets the next turn after ours (the turn order is 0 2 1), unless fear takes it
	const auto * other = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
	const auto * frightened = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 9), 25);
	const_cast<CStack *>(frightened)->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::FEARFUL, BonusSource::OTHER, 100, BonusSourceID()));

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	ASSERT_EQ(battle()->battleActiveUnit()->unitId(), ours->unitId());
	{
		std::vector<battle::Units> queue;
		serverView()->battleGetTurnOrder(queue, 10, 1);
		std::string order;
		for(const auto & round : queue)
			for(const auto * u : round)
				order += " " + std::to_string(u->unitId());
		out << "FEAR turn order" << order << std::endl;
	}
	MCTSAction defend;
	defend.kind = MCTSAction::Kind::DEFEND;
	defend.unitId = ours->unitId();
	const auto predictions = mcts->sampleOutcomes(BattleID(0), defend, 4, 1);

	EXPECT_TRUE(act(BattleAction::makeDefend(ours)));
	const auto * serverNext = battle()->battleActiveUnit();
	ASSERT_NE(serverNext, nullptr);
	out << "FEAR server next=" << serverNext->unitId() << " frightened fear=" << frightened->fear << std::endl;
	EXPECT_EQ(serverNext->unitId(), other->unitId());
	EXPECT_TRUE(frightened->fear);
	for(const auto & p : predictions)
	{
		out << "FEAR model next=" << p.nextActiveUnit << std::endl;
		EXPECT_EQ(p.nextActiveUnit, static_cast<int32_t>(other->unitId()));
	}
}


/// A berserk unit attacks by itself (BattleProcessor::makeAutomaticBattleAction). The server does not run onActionMade
/// for such an action, so good morale never gives the unit a second turn after it. The model rolled morale after it
TEST_F(MagicModelTest, NoMoraleAfterAutomaticAction)
{
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	const auto * ours = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
	// the berserk unit gets the turn after ours (the turn order is 0 2 1) and attacks the unit next to it
	const auto * neighbour = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 8), 25);
	const auto * berserk = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 9), 25);
	const_cast<CStack *>(berserk)->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::ATTACKS_NEAREST_CREATURE, BonusSource::OTHER, 0, BonusSourceID()));
	const_cast<CStack *>(berserk)->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::MORALE, BonusSource::OTHER, 3, BonusSourceID()));
	ASSERT_GT(berserk->moraleVal(), 0);

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	ASSERT_EQ(battle()->battleActiveUnit()->unitId(), ours->unitId());
	MCTSAction defend;
	defend.kind = MCTSAction::Kind::DEFEND;
	defend.unitId = ours->unitId();
	// with morale +3 a roll after the attack would give a second turn in about one sample of eight. The model plays
	// that turn at once, a second berserk attack, so it shows as more damage than one strike can do
	const int64_t singleStrikeMax = mcts->modelDamageRange(BattleID(0), berserk->unitId(), neighbour->unitId(), false).damage.max;
	const int64_t neighbourHealth = neighbour->getAvailableHealth();
	const auto predictions = mcts->sampleOutcomes(BattleID(0), defend, 64, 1);

	EXPECT_TRUE(act(BattleAction::makeDefend(ours)));
	const auto * serverNext = battle()->battleActiveUnit();
	ASSERT_NE(serverNext, nullptr);
	out << "AUTOMATIC server next=" << serverNext->unitId() << " neighbour hp=" << neighbour->getAvailableHealth() << std::endl;
	EXPECT_NE(serverNext->unitId(), berserk->unitId());
	EXPECT_LT(neighbour->getAvailableHealth(), 25 * neighbour->getMaxHealth());
	EXPECT_LE(neighbourHealth - neighbour->getAvailableHealth(), singleStrikeMax);
	int secondTurns = 0;
	for(const auto & p : predictions)
	{
		ASSERT_TRUE(p.valid);
		const int64_t lost = neighbourHealth - p.units.at(neighbour->unitId()).second;
		if(p.nextActiveUnit == static_cast<int32_t>(berserk->unitId()) || lost > singleStrikeMax)
			++secondTurns;
	}
	out << "AUTOMATIC one strike at most " << singleStrikeMax << ", model samples where the berserk unit acts again: " << secondTurns << " of " << predictions.size() << std::endl;
	EXPECT_EQ(secondTurns, 0);
}

/// The opponent's familiars channel part of a hero spell's cost to the opponent hero. The model is our side's view:
/// it does not see the enemy hero's spellbook or skills, but it sees the familiars and the enemy hero's mana,
/// so it must give the enemy the same mana as the server, with the spell played in full and in the cheaper evaluation
TEST_F(MagicModelTest, ManaChannelledToEnemy)
{
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	const auto * target = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 25);
	addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);
	addStack(BattleSide::DEFENDER, creatureByName("core:familiar"), BattleHex(14, 9), 10);

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	const auto * spell = SpellID(SpellID::LIGHTNING_BOLT).toSpell();
	teachSpell(attackerSideHero, spell->getId());
	const battle::Target aim{battle::Destination(target)};
	const int enemyManaBefore = defenderSideHero->mana;

	std::map<std::string, int> modelGain;
	for(const bool fullCast : {true, false})
	{
		auto hb = mcts->modelBattle(BattleID(0));
		const int before = hb->getHeroMana(BattleSide::DEFENDER);
		spells::BattleCast cast(hb.get(), attackerSideHero, spells::Mode::HERO, spell);
		if(fullCast)
			cast.cast(hb->getServerCallback(), aim);
		else
			cast.castEval(hb->getServerCallback(), aim);
		modelGain[fullCast ? "cast" : "castEval"] = hb->getHeroMana(BattleSide::DEFENDER) - before;
	}

	ASSERT_TRUE(castAsHero(attackerSideHero, spell->getId(), aim));
	const int serverGain = defenderSideHero->mana - enemyManaBefore;
	out << "MANA_CHANNEL server=" << serverGain << " cast=" << modelGain["cast"] << " castEval=" << modelGain["castEval"] << std::endl;
	EXPECT_GT(serverGain, 0);
	EXPECT_EQ(modelGain["cast"], serverGain);
	EXPECT_EQ(modelGain["castEval"], serverGain);
}

/// One spell cast at two masteries on the same unit: on the server only the effects of the higher mastery count
/// (CBonusSystemNode::limitBonuses), the weaker one stays on the unit and counts again once the stronger one is gone.
/// In a battle a dragon fly's Weakness (-3) and then a hero's advanced Weakness (-6) left the unit -9 in the model
TEST_F(MagicModelTest, SameSpellAtTwoMasteries)
{
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	const auto * target = addStack(BattleSide::DEFENDER, creatureByName("core:archangel"), BattleHex(14, 3), 5);
	addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 25);

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	const auto * spell = SpellID(SpellID::WEAKNESS).toSpell();
	teachSpell(attackerSideHero, spell->getId());
	const battle::Target aim{battle::Destination(target)};
	const int baseAttack = target->getAttack(false);

	// the weaker effect first, as the dragon fly's
	setMagicMastery(attackerSideHero, MasteryLevel::NONE);
	ASSERT_TRUE(castAsHero(attackerSideHero, spell->getId(), aim));
	const int weakAttack = target->getAttack(false);
	battle()->getSide(BattleSide::ATTACKER).castSpellsCount = 0;
	battle()->getSide(BattleSide::ATTACKER).usedSpellsHistory.clear();
	setMagicMastery(attackerSideHero, MasteryLevel::ADVANCED);

	std::map<std::string, int> modelAttack;
	for(const bool fullCast : {true, false})
	{
		auto hb = mcts->modelBattle(BattleID(0));
		spells::BattleCast cast(hb.get(), attackerSideHero, spells::Mode::HERO, spell);
		if(fullCast)
			cast.cast(hb->getServerCallback(), aim);
		else
			cast.castEval(hb->getServerCallback(), aim);
		modelAttack[fullCast ? "cast" : "castEval"] = hb->battleGetUnitByID(target->unitId())->getAttack(false);
	}

	ASSERT_TRUE(castAsHero(attackerSideHero, spell->getId(), aim));
	const int serverAttack = target->getAttack(false);
	out << "SAME_SPELL base=" << baseAttack << " weak=" << weakAttack << " server=" << serverAttack << " cast=" << modelAttack["cast"] << " castEval=" << modelAttack["castEval"] << std::endl;
	EXPECT_LT(weakAttack, baseAttack);
	EXPECT_LT(serverAttack, weakAttack);
	EXPECT_EQ(modelAttack["cast"], serverAttack);
	EXPECT_EQ(modelAttack["castEval"], serverAttack);

	// the stronger effect ends first: the weaker one counts again, on the server and in a model made after both casts
	std::vector<Bonus> stronger;
	for(const auto & b : target->getExportedBonusList())
	{
		if(b->source == BonusSource::SPELL_EFFECT && b->sid.as<SpellWithMasteryID>().getMastery() == MasteryLevel::ADVANCED)
			stronger.push_back(*b);
	}
	ASSERT_FALSE(stronger.empty());
	auto hb = mcts->modelBattle(BattleID(0));
	EXPECT_EQ(hb->battleGetUnitByID(target->unitId())->getAttack(false), serverAttack);
	// the model reads the live unit, so it is asked before the server changes that unit
	hb->removeUnitBonus(target->unitId(), stronger);
	const int modelAfter = hb->battleGetUnitByID(target->unitId())->getAttack(false);
	battle()->removeUnitBonus(target->unitId(), stronger);
	out << "SAME_SPELL after the stronger one ends: server=" << target->getAttack(false) << " model=" << modelAfter << std::endl;
	EXPECT_EQ(target->getAttack(false), weakAttack);
	EXPECT_EQ(modelAfter, weakAttack);
}

/// The enemy hero's spells as our AI sees them. The AI does not see the enemy's spellbook, secondary skills or
/// artifacts; it sees the hero's window, the spells cast, the units each cast touched, the effects' rounds and the
/// damage. After the enemy hero casts a spell once, the model must cast that spell again as the server does:
/// mass or not, as many rounds, as much damage. A spell the enemy has not cast is not known.
struct EnemySpellCase
{
	const char * spell;
	int mastery;
	int power;
};

class EnemyHeroSpellTest : public MagicModelTest, public ::testing::WithParamInterface<EnemySpellCase>
{
};

TEST_P(EnemyHeroSpellTest, CastAgainAsSeen)
{
	const auto & c = GetParam();
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	auto * ourFirst = addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(2, 3), 40);
	auto * ourSecond = addStack(BattleSide::ATTACKER, creatureByName("core:swordsman"), BattleHex(2, 7), 15);
	auto * theirFirst = addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(14, 3), 40);
	addStack(BattleSide::DEFENDER, creatureByName("core:swordsman"), BattleHex(14, 7), 15);

	const CSpell * spell = nullptr;
	for(const auto * s : LIBRARY->spellh->getObjects())
		if(s->getJsonKey() == c.spell)
			spell = s;
	ASSERT_NE(spell, nullptr) << c.spell;
	teachSpell(defenderSideHero, spell->getId());
	setMagicMastery(defenderSideHero, c.mastery);
	defenderSideHero->setPrimarySkill(PrimarySkill::SPELL_POWER, c.power, ChangeValueMode::ABSOLUTE);

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	// the events a client passes to its AI
	server.afterApply = [this](CPackForClient & pack)
	{
		if(auto * p = dynamic_cast<BattleSpellCast *>(&pack))
			ai->battleSpellCast(BattleID(0), p);
		else if(auto * p = dynamic_cast<SetStackEffect *>(&pack))
			ai->battleStacksEffectsSet(BattleID(0), *p);
		else if(auto * p = dynamic_cast<StacksInjured *>(&pack))
			ai->battleStacksAttacked(BattleID(0), p->stacks, false);
	};
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	const bool positive = spell->isPositive();
	const CStack * firstTarget = positive ? theirFirst : ourFirst;
	const CStack * secondTarget = positive ? theirFirst : ourSecond;
	auto aimAt = [&](const CStack * t) { return spell->getTargetType() == spells::AimType::LOCATION ? battle::Target{battle::Destination(t->getPosition())} : battle::Target{battle::Destination(t)}; };

	EXPECT_TRUE(mcts->enemyHero.spells.empty()) << c.spell << ": known before any cast";
	ASSERT_TRUE(castAsHero(defenderSideHero, spell->getId(), aimAt(firstTarget))) << c.spell;
	ASSERT_EQ(mcts->enemyHero.spells.size(), 1u) << c.spell;
	auto & known = mcts->enemyHero.spell(spell->getId());

	// the second cast: the model's guess first, then the server
	battle()->getSide(BattleSide::DEFENDER).castSpellsCount = 0;
	MCTSAction action;
	action.kind = MCTSAction::Kind::HERO_SPELL;
	action.unitId = battle()->stacks.back()->unitId();
	action.spell = spell->getId();
	action.aims.emplace_back(spell->getTargetType() == spells::AimType::LOCATION ? -1 : static_cast<int32_t>(secondTarget->unitId()), secondTarget->getPosition());
	action.guessedHero = mcts->enemyHero.guessFor(known);

	auto hb = mcts->modelBattle(BattleID(0));
	const int manaBefore = defenderSideHero->mana;
	const bool modelCast = CMCTSBattleAI::modelHeroSpell(hb, action);
	const int modelMana = hb->getHeroMana(BattleSide::DEFENDER);
	ASSERT_TRUE(castAsHero(defenderSideHero, spell->getId(), aimAt(secondTarget))) << c.spell;

	std::ostringstream diff;
	for(const auto * u : serverView()->battleGetUnitsIf([](const battle::Unit *) { return true; }))
	{
		const auto * m = hb->battleGetUnitByID(u->unitId());
		if(!m)
		{
			diff << " unit" << u->unitId() << ":missing";
			continue;
		}
		if(m->getAvailableHealth() != u->getAvailableHealth())
			diff << " unit" << u->unitId() << ".health:" << u->getAvailableHealth() << "/" << m->getAvailableHealth();
		auto rounds = [&](const battle::Unit * x)
		{
			int r = 0;
			for(const auto & b : *x->getBonuses(Selector::source(BonusSource::SPELL_EFFECT, BonusSourceID(spell->getId()))))
				r = std::max<int>(r, b->turnsRemain);
			return r;
		};
		if(rounds(m) != rounds(u))
			diff << " unit" << u->unitId() << ".rounds:" << rounds(u) << "/" << rounds(m);
	}
	const int serverMana = defenderSideHero->mana;
	out << "ENEMY_SPELL " << c.spell << " mastery=" << c.mastery << " power=" << c.power
		<< " known_level=" << known.minLevel << "-" << known.maxLevel << " guessed_level=" << action.guessedHero->level
		<< " duration=" << action.guessedHero->duration << " damage_scale=" << action.guessedHero->damageScale
		<< " model_cast=" << modelCast << " mana server=" << (manaBefore - serverMana) << " model=" << (manaBefore - modelMana)
		<< " diffs(server/model):" << (diff.str().empty() ? " none" : diff.str()) << std::endl;

	EXPECT_TRUE(modelCast) << c.spell;
	// what the agreed rule promises: the rounds of the effects, mass or not, and the damage; the mana the cast took
	// shows the level well enough here for the cost
	EXPECT_TRUE(diff.str().empty()) << c.spell << diff.str();
	EXPECT_EQ(manaBefore - modelMana, manaBefore - serverMana) << c.spell;
	server.afterApply = nullptr;
}

INSTANTIATE_TEST_SUITE_P(MagicModelTest, EnemyHeroSpellTest, ::testing::Values(
	EnemySpellCase{"core:lightningBolt", 2, 5},
	EnemySpellCase{"core:magicArrow", 0, 3},
	EnemySpellCase{"core:slow", 3, 4},
	EnemySpellCase{"core:slow", 1, 4},
	EnemySpellCase{"core:bless", 0, 6},
	EnemySpellCase{"core:curse", 3, 2}));

/// A clone is a new unit of the side's army: on the server (BattleInfo::addUnit, CStack::localInit) it gets the bonuses
/// of the army, the hero and the creature, not those of the unit it copies. A morale bonus of the copied unit alone
/// does not go to the clone, an enemy Ghost Dragon's -1 does. In a battle the model's clone missed that -1: the model
/// made the clone's bonus node before it knew the clone's owner
class CloneMoraleTest : public MagicModelTest, public ::testing::WithParamInterface<BattleSide>
{
};

TEST_P(CloneMoraleTest, AsOnServer)
{
	startGame();
	gameHandler->randomizer->setSeed(1);
	startBattle();
	battle()->stacks.clear();
	const BattleSide side = GetParam();
	const BattleSide enemy = side == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
	auto * hero = side == BattleSide::ATTACKER ? attackerSideHero : defenderSideHero;
	const auto * original = addStack(side, creatureByName("core:lizardWarrior"), BattleHex(side == BattleSide::ATTACKER ? 2 : 14, 3), 12);
	addStack(enemy, creatureByName("core:pikeman"), BattleHex(side == BattleSide::ATTACKER ? 14 : 2, 3), 25);
	// its -1 morale to the enemy goes by the owner of the unit (OppositeSideLimiter), the clone's too
	addStack(enemy, creatureByName("core:ghostDragon"), BattleHex(side == BattleSide::ATTACKER ? 14 : 2, 7), 1);
	const_cast<CStack *>(original)->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::MORALE, BonusSource::OTHER, 2, BonusSourceID()));

	callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &client);
	callback->onBattleStarted(battle());
	ai = AIFactory::createBattleAI("MCTSBattleAI");
	ai->initBattleInterface(gameHandler, callback);
	ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	mcts = dynamic_cast<CMCTSBattleAI *>(ai.get());
	ASSERT_NE(mcts, nullptr);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	const auto * spell = SpellID(SpellID::CLONE).toSpell();
	setMagicMastery(hero, MasteryLevel::EXPERT);
	teachSpell(hero, spell->getId());
	const battle::Target aim{battle::Destination(original)};
	const auto describe = [](const battle::Unit * u)
	{
		std::string text = "morale=" + std::to_string(u->moraleVal()) + " luck=" + std::to_string(u->luckVal()) + " bonuses:";
		for(const auto & b : *u->getBonusesOfType(BonusType::MORALE))
			text += " " + std::to_string(b->val) + "/" + std::to_string(vstd::to_underlying(b->source));
		return text;
	};
	const auto cloneOf = [&original](const CBattleInfoCallback & view) -> const battle::Unit *
	{
		const auto units = view.battleGetUnitsIf([&original](const battle::Unit * u) { return u->unitId() != original->unitId() && u->unitSide() == original->unitSide() && u->alive(); });
		return units.empty() ? nullptr : units.front();
	};

	auto hb = mcts->modelBattle(BattleID(0));
	spells::BattleCast cast(hb.get(), hero, spells::Mode::HERO, spell);
	cast.cast(hb->getServerCallback(), aim);
	const auto * modelClone = cloneOf(*hb);

	ASSERT_TRUE(castAsHero(hero, spell->getId(), aim));
	const auto * serverClone = cloneOf(*serverView());
	ASSERT_NE(serverClone, nullptr);
	ASSERT_NE(modelClone, nullptr);
	out << "CLONE original " << describe(original) << std::endl;
	out << "CLONE server " << describe(serverClone) << std::endl;
	out << "CLONE model " << describe(modelClone) << std::endl;
	EXPECT_NE(original->moraleVal(), serverClone->moraleVal());
	EXPECT_EQ(modelClone->moraleVal(), serverClone->moraleVal());
	EXPECT_EQ(modelClone->luckVal(), serverClone->luckVal());
}

INSTANTIATE_TEST_SUITE_P(BothSides, CloneMoraleTest, ::testing::Values(BattleSide::ATTACKER, BattleSide::DEFENDER));
}
#endif
