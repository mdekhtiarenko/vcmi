/*
 * StackWithBonuses.cpp, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#include "StdInc.h"
#include "StackWithBonuses.h"

#include <vcmi/events/EventBus.h>

#include "../../lib/battle/BattleLayout.h"
#include "../../lib/battle/actions/AutomaticActions.h"
#include "../../lib/bonuses/BonusSelector.h"
#include "../../lib/bonuses/BonusParameters.h"

#include "../../lib/bonuses/BonusParameters.h"
#include "../../lib/battleScripts/IBattleEventScript.h"
#include "../../lib/scripting/ScriptService.h"
#include "../../lib/spells/AbilityCaster.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/spells/ISpellMechanics.h"
#include "../../lib/spells/AbilityCaster.h"
#include "../../lib/bonuses/BonusParameters.h"
#include "../../lib/battle/CObstacleInstance.h"
#include "../../lib/entities/building/TownFortifications.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/IGameSettings.h"
#include "../../lib/CStack.h"
#include "../../lib/gameState/InfoAboutArmy.h"
#include "../../lib/bonuses/Limiters.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/gameState/GameStatePackVisitor.h"
#include "../../lib/networkPacks/PacksForClient.h"
#include "../../lib/networkPacks/PacksForClientBattle.h"
#include "../../lib/networkPacks/SetStackEffect.h"

namespace BattleModel
{

void actualizeEffect(TBonusListPtr target, const Bonus & ef)
{
	for(auto & bonus : *target) //TODO: optimize
	{
		// the same match as BattleInfo::addOrUpdateUnitBonus
		if(bonus->source == BonusSource::SPELL_EFFECT && bonus->sid == ef.sid && bonus->type == ef.type && bonus->subtype == ef.subtype && bonus->valType == ef.valType)
		{
			if(bonus->turnsRemain < ef.turnsRemain)
			{
				bonus.reset(new Bonus(*bonus));

				bonus->turnsRemain = ef.turnsRemain;
			}
		}
	}
}

StackWithBonuses::StackWithBonuses(const HypotheticBattle * Owner, const battle::CUnitState * Stack)
	: battle::CUnitState(),
	origBearer(Stack->getBonusBearer()),
	owner(Owner),
	type(Stack->unitType()),
	baseAmount(Stack->unitBaseAmount()),
	id(Stack->unitId()),
	side(Stack->unitSide()),
	player(Stack->unitOwner()),
	slot(Stack->unitSlot()),
	treeVersionLocal(0)
{
	localInit(Owner);

	battle::CUnitState::operator=(*Stack);
}

StackWithBonuses::StackWithBonuses(const HypotheticBattle * Owner, const battle::Unit * Stack)
	: battle::CUnitState(),
	origBearer(Stack->getBonusBearer()),
	owner(Owner),
	type(Stack->unitType()),
	baseAmount(Stack->unitBaseAmount()),
	id(Stack->unitId()),
	side(Stack->unitSide()),
	player(Stack->unitOwner()),
	slot(Stack->unitSlot()),
	treeVersionLocal(0)
{
	localInit(Owner);

	auto state = Stack->acquireState();
	battle::CUnitState::operator=(*state);
}

StackWithBonuses::StackWithBonuses(const HypotheticBattle * Owner, const battle::UnitInfo & info)
	: battle::CUnitState(),
	origBearer(nullptr),
	owner(Owner),
	baseAmount(info.count),
	id(info.id),
	side(info.side),
	slot(SlotID::SUMMONED_SLOT_PLACEHOLDER),
	treeVersionLocal(0)
{
	type = info.type.toCreature();
	origBearer = type;
	// before the bearer below, which takes it as its owner: limiters such as OppositeSideLimiter (a Ghost Dragon's
	// -1 morale to the enemy) go by the owner
	player = Owner->getSidePlayer(side);

	// as CStack::localInit for a stack without a garrison base: bonuses of the side's army (and, through it,
	// of the hero and the battle) and of the creature type
	if(const CArmedInstance * army = Owner->armyForAddedUnit(side))
	{
		CStackBasicDescriptor base(info.type, info.count);
		addedUnitBearer = std::make_shared<CStack>(&base, player, id, side, *army, Owner->battleTerrainType());
		addedUnitBearer->position = info.position;
		origBearer = static_cast<const CBonusSystemNode *>(addedUnitBearer.get());
	}

	localInit(Owner);

	position = info.position;
	summoned = info.summoned;
}

StackWithBonuses::~StackWithBonuses() = default;

StackWithBonuses & StackWithBonuses::operator=(const battle::CUnitState & other)
{
	battle::CUnitState::operator=(other);
	return *this;
}

const CCreature * StackWithBonuses::unitType() const
{
	return type;
}

int32_t StackWithBonuses::unitBaseAmount() const
{
	return baseAmount;
}

uint32_t StackWithBonuses::unitId() const
{
	return id;
}

BattleSide StackWithBonuses::unitSide() const
{
	return side;
}

PlayerColor StackWithBonuses::unitOwner() const
{
	return player;
}

SlotID StackWithBonuses::unitSlot() const
{
	return slot;
}

TConstBonusListPtr StackWithBonuses::getAllBonuses(const CSelector & selector, const std::string & cachingStr) const
{
	auto ret = std::make_shared<BonusList>();
	TConstBonusListPtr originalList = origBearer->getAllBonuses(selector, cachingStr);

	vstd::copy_if(*originalList, std::back_inserter(*ret), [this](const std::shared_ptr<Bonus> & b)
	{
		return !vstd::contains(bonusesToRemove, b);
	});

	// A battle bonus that holds only on some hexes (the moat's defence penalty, UNIT_ON_HEXES) follows where the
	// unit stands in the model, not where the live unit stands that the other bonuses come from
	const auto * liveUnit = dynamic_cast<const battle::Unit *>(origBearer);
	const auto * battleNode = dynamic_cast<const CBonusSystemNode *>(owner->getBonusBearer());
	if(liveUnit && battleNode && liveUnit->getPosition() != getPosition())
	{
		auto standsOn = [](const BattleHexArray & applicable, const BattleHexArray & hexes)
		{
			return std::ranges::any_of(hexes, [&applicable](const BattleHex & hex) { return applicable.contains(hex); });
		};
		const BattleHexArray liveHexes = liveUnit->getPosition().isValid() ? liveUnit->getHexes() : BattleHexArray();
		const BattleHexArray modelHexes = getPosition().isValid() ? getHexes() : BattleHexArray();

		for(const auto & bonus : battleNode->getExportedBonusList())
		{
			const auto limiter = std::dynamic_pointer_cast<const UnitOnHexLimiter>(bonus->limiter);
			if(!limiter || !selector(bonus.get()))
				continue;
			const bool liveOn = standsOn(limiter->applicableHexes, liveHexes);
			const bool modelOn = standsOn(limiter->applicableHexes, modelHexes);
			if(liveOn && !modelOn)
				ret->remove_if([&limiter](const Bonus * b) { return b->limiter == limiter; });
			else if(!liveOn && modelOn)
				ret->push_back(bonus);
		}
	}


	for(const Bonus & bonus : bonusesToUpdate)
	{
		if(selector(&bonus))
		{
			if(ret->getFirst(Selector::source(BonusSource::SPELL_EFFECT, bonus.sid).And(Selector::typeSubtypeValueType(bonus.type, bonus.subtype, bonus.valType))))
			{
				actualizeEffect(ret, bonus);
			}
			else
			{
				auto b = std::make_shared<Bonus>(bonus);
				ret->push_back(b);
			}
		}
	}

	for(auto & bonus : bonusesToAdd)
	{
		auto b = std::make_shared<Bonus>(bonus);
		if(selector(b.get()))
			ret->push_back(b);
	}
	keepHighestMastery(*ret, selector);
	//TODO limiters?
	return ret;
}

void StackWithBonuses::keepHighestMastery(BonusList & ret, const CSelector & selector) const
{
	// CBonusSystemNode::limitBonuses: when the unit has effects of one spell cast at several masteries, only the
	// effects of the highest mastery count (a hero's advanced Weakness, -6, over a dragon fly's basic one, -3, which
	// the unit keeps until it runs out). The live unit's list is already limited so, but the model adds and removes
	// effects of its own
	const auto isSpellEffect = [](const Bonus & b)
	{
		return b.source == BonusSource::SPELL_EFFECT && b.type != BonusType::SPELL_CAST_COUNTER;
	};
	const auto spellOf = [](const Bonus & b) { return b.sid.as<SpellWithMasteryID>().getSpellID(); };
	const auto masteryOf = [](const Bonus & b) { return b.sid.as<SpellWithMasteryID>().getMastery(); };

	std::map<SpellID, int> highest;
	const auto note = [&](const Bonus & b)
	{
		if(isSpellEffect(b))
			highest.try_emplace(spellOf(b), -1);
	};
	for(const auto & b : bonusesToAdd)
		note(b);
	for(const auto & b : bonusesToUpdate)
		note(b);
	for(const auto & b : bonusesToRemove)
		note(*b);
	if(highest.empty())
		return;

	// the unit's own effects of these spells, also those of a lower mastery that the live unit's list leaves out
	std::vector<std::shared_ptr<Bonus>> own;
	if(const auto * node = dynamic_cast<const CBonusSystemNode *>(origBearer))
	{
		for(const auto & b : node->getExportedBonusList())
		{
			if(isSpellEffect(*b) && highest.count(spellOf(*b)) && !vstd::contains(bonusesToRemove, b))
				own.push_back(b);
		}
	}

	const auto raise = [&](const Bonus & b)
	{
		if(isSpellEffect(b) && highest.count(spellOf(b)))
			vstd::amax(highest[spellOf(b)], masteryOf(b));
	};
	for(const auto & b : own)
		raise(*b);
	for(const auto & b : bonusesToAdd)
		raise(b);
	for(const auto & b : bonusesToUpdate)
		raise(b);
	for(const auto & b : ret)
		raise(*b);

	ret.remove_if([&](const Bonus * b)
	{
		return isSpellEffect(*b) && highest.count(spellOf(*b)) && masteryOf(*b) < highest.at(spellOf(*b));
	});

	// an effect that the live unit's list left out under a stronger one comes back once the model removes that one
	for(const auto & b : own)
	{
		if(masteryOf(*b) != highest.at(spellOf(*b)) || !selector(b.get()))
			continue;
		// the list may already hold it, or a copy with a longer duration (actualizeEffect)
		const bool listed = std::any_of(ret.begin(), ret.end(), [&b](const std::shared_ptr<Bonus> & r)
		{
			return r->source == b->source && r->sid == b->sid && r->type == b->type && r->subtype == b->subtype && r->valType == b->valType;
		});
		if(!listed)
			ret.push_back(b);
	}
}

int32_t StackWithBonuses::getTreeVersion() const
{
	// every local change raises treeVersionLocal and the owner's version never goes down, so the sum
	// only grows; returning the owner's version alone once the local lists are empty again could hand
	// out a number that the unit's bonus cache has already seen with other bonuses
	return owner->getTreeVersion() + treeVersionLocal;
}

void StackWithBonuses::addUnitBonus(const std::vector<Bonus> & bonus)
{
	vstd::concatenate(bonusesToAdd, bonus);
	treeVersionLocal++;
}

void StackWithBonuses::updateUnitBonus(const std::vector<Bonus> & bonus)
{
	for(const Bonus & one : bonus)
	{
		// BattleInfo::addOrUpdateUnitBonus: a spell effect that the unit already has gets the longer duration. Here the
		// effect may already be a local copy (reduceDurations moves the stack's timed effects into bonusesToAdd), or an
		// earlier update; a second entry would count the effect twice
		const auto sameEffect = [&one](const Bonus & b)
		{
			return b.source == BonusSource::SPELL_EFFECT && one.source == b.source && b.sid == one.sid
				&& b.type == one.type && b.subtype == one.subtype && b.valType == one.valType;
		};
		auto added = std::find_if(bonusesToAdd.begin(), bonusesToAdd.end(), sameEffect);
		if(added != bonusesToAdd.end())
		{
			vstd::amax(added->turnsRemain, one.turnsRemain);
			continue;
		}
		auto updated = std::find_if(bonusesToUpdate.begin(), bonusesToUpdate.end(), sameEffect);
		if(updated != bonusesToUpdate.end())
		{
			vstd::amax(updated->turnsRemain, one.turnsRemain);
			continue;
		}
		bonusesToUpdate.push_back(one);
	}
	treeVersionLocal++;
}

void StackWithBonuses::removeUnitBonus(const std::vector<Bonus> & bonus)
{
	for(auto & one : bonus)
	{
		CSelector selector([&one](const Bonus * b) -> bool
		{
			//compare everything but turnsRemain, limiter and propagator
			return one.duration == b->duration
				&& one.type == b->type
				&& one.subtype == b->subtype
				&& one.source == b->source
				&& one.val == b->val
				&& one.sid == b->sid
				&& one.valType == b->valType
				&& one.effectRange == b->effectRange;
		});

		removeUnitBonus(selector);
	}
}

void StackWithBonuses::removeUnitBonus(const CSelector & selector)
{
	TConstBonusListPtr toRemove = origBearer->getBonuses(selector);

	for(auto b : *toRemove)
		bonusesToRemove.insert(b);

	vstd::erase_if(bonusesToAdd, [&](const Bonus & b){return selector(&b);});
	vstd::erase_if(bonusesToUpdate, [&](const Bonus & b){return selector(&b);});

	treeVersionLocal++;
}

void StackWithBonuses::reduceDurations()
{
	bool changed = false;

	// a spell's update keeps the longer of the two durations (see actualizeEffect), so the stack's own
	// timed effect is folded into its update before both are counted down
	const auto * node = dynamic_cast<const CBonusSystemNode *>(origBearer);
	if(node)
	{
		for(const auto & b : node->getExportedBonusList())
		{
			if(!Bonus::NTurns(b.get()) || vstd::contains(bonusesToRemove, b))
				continue;

			auto update = std::find_if(bonusesToUpdate.begin(), bonusesToUpdate.end(), [&b](const Bonus & u)
			{
				// the same match as BattleInfo::addOrUpdateUnitBonus
				return b->source == BonusSource::SPELL_EFFECT && u.source == b->source && u.sid == b->sid
					&& u.type == b->type && u.subtype == b->subtype && u.valType == b->valType;
			});

			bonusesToRemove.insert(b);
			if(update != bonusesToUpdate.end())
				vstd::amax(update->turnsRemain, b->turnsRemain);
			else
				bonusesToAdd.push_back(*b);
			changed = true;
		}
	}

	auto countDown = [&changed](std::vector<Bonus> & list)
	{
		for(auto & b : list)
		{
			if(Bonus::NTurns(&b))
			{
				b.turnsRemain--;
				changed = true;
			}
		}
		vstd::erase_if(list, [](const Bonus & b){ return Bonus::NTurns(&b) && b.turnsRemain <= 0; });
	};
	countDown(bonusesToAdd);
	countDown(bonusesToUpdate);

	if(changed)
		treeVersionLocal++;
}

int32_t StackWithBonuses::magicResistance() const
{
	int32_t resistance = AFactionMember::magicResistance();

	int32_t aura = 0;
	for(const auto * one : owner->battleAdjacentUnits(this))
	{
		// a hypnotized unicorn protects units of the player controlling it
		if(owner->battleGetOwner(one) == owner->battleGetOwner(this))
			vstd::amax(aura, one->valOfBonuses(BonusType::SPELL_RESISTANCE_AURA));
	}
	vstd::abetween(aura, 0, 100);
	vstd::abetween(resistance, 0, 100);
	const float castChance = (100 - resistance) * (100 - aura) / 100.0;

	return static_cast<int32_t>(100 - castChance);
}

std::string StackWithBonuses::getDescription() const
{
	std::ostringstream oss;
	oss << unitOwner().toString();
	oss << " battle stack [" << unitId() << "]: " << getCount() << " of ";
	if(type)
		oss << type->getJsonKey();
	else
		oss << "[UNDEFINED TYPE]";

	oss << " from slot " << slot;

	return oss.str();
}

void StackWithBonuses::spendMana(ServerCallback * server, const int spellCost) const
{
	// as CStack::spendMana, which sends BattleSetStackProperty CASTS: the unit's spell casts left go down by the cost.
	// The model's cast changes this copy only, as CUnitStateDetached::spendMana does
	const_cast<StackWithBonuses *>(this)->casts.use(spellCost);
}

HypotheticBattle::HypotheticBattle(const Environment * ENV, Subject realBattle)
	: BattleProxy(realBattle),
	env(ENV),
	bonusTreeVersion(1)
{
	auto activeUnit = realBattle->battleActiveUnit();
	activeUnitId = activeUnit ? activeUnit->unitId() : -1;

	nextId = 0x00F00000;

	localEnvironment.reset(new HypotheticEnvironment(this, env));
	serverCallback.reset(new HypotheticServerCallback(this));

	keepAllUnitsForResistanceAura();
}

void HypotheticBattle::keepAllUnitsForResistanceAura()
{
	const auto all = getUnitsIf([](const battle::Unit *) { return true; });
	const bool aura = std::any_of(all.begin(), all.end(), [](const battle::Unit * unit)
	{
		return unit->hasBonusOfType(BonusType::SPELL_RESISTANCE_AURA);
	});
	if(!aura)
		return;
	for(const auto * unit : all)
		getForUpdate(unit->unitId());
}

bool HypotheticBattle::unitHasAmmoCart(const battle::Unit * unit) const
{
	// as CStack::unitHasAmmoCart: the first ammo cart of the unit's owner decides, alive or dead
	for(const auto * other : getUnitsIf([](const battle::Unit *) { return true; }))
	{
		if(battleMatchOwner(other, unit, true) && other->isAmmoCart())
			return other->alive();
	}

	// ammo cart works during creature bank battle while not on battlefield
	const auto * ownerHero = battleGetOwnerHero(unit);
	if(ownerHero && ownerHero->artifactsWorn.find(ArtifactPosition::MACH2) != ownerHero->artifactsWorn.end())
		return ownerHero->artifactsWorn.at(ArtifactPosition::MACH2).getArt()->getTypeId() == ArtifactID::AMMO_CART;
	return false;
}

bool HypotheticBattle::knowsManualControl(const battle::Unit & unit, CreatureID machine, vstd::RNG * rng) const
{
	const BattleSide viewSide = battleGetMySide();
	if(viewSide != BattleSide::ALL_KNOWING && viewSide != unit.unitSide())
		return false;

	const auto * hero = battleGetOwnerHero(&unit);
	if(!hero)
		return false;

	// as GameRandomizer::rollCombatAbility
	const int chance = hero->valOfBonuses(BonusType::MANUAL_CONTROL, BonusSubtypeID(machine));
	if(chance <= 0)
		return false;
	if(chance >= 100)
		return true;
	return rng ? rng->nextInt(99) < chance : chance >= 50;
}

std::optional<BattleAction> HypotheticBattle::automaticWarMachineAction(const battle::Unit & unit, vstd::RNG * rng) const
{
	return AutomaticActions::chooseWarMachineAction(*this, unit, [this, rng](const battle::Unit & machine, CreatureID creature)
	{
		return knowsManualControl(machine, creature, rng);
	});
}

namespace
{
/// The spell that the unit's ability of this type casts, as unitAction.lua's getTriggerSpell takes it from the bonus subtype
const CSpell * abilitySpell(const battle::Unit & unit, BonusType ability)
{
	const auto bonus = unit.getBonus(Selector::type()(ability));
	if(!bonus)
		return nullptr;
	return bonus->subtype.as<SpellID>().toSpell();
}
}

bool HypotheticBattle::canFirstAid(const battle::Unit & healer, const battle::Unit & healed) const
{
	// heal.lua canHeal: a unit of the healer's side that the spell would affect, never an immune one
	const CSpell * spell = abilitySpell(healer, BonusType::HEALER);
	if(!spell || !healed.alive() || healed.unitSide() != healer.unitSide())
		return false;
	const spells::BattleCast check(this, &healer, spells::Mode::SPELL_LIKE_ATTACK, spell);
	const auto mechanics = spell->battleMechanics(&check);
	const spells::Target target = {battle::Destination(&healed, healed.getPosition())};
	return mechanics->canBeCastAt(target) && mechanics->isReceptive(&healed);
}

bool HypotheticBattle::applyFirstAid(uint32_t healerId, std::optional<uint32_t> healedId)
{
	const auto * healer = battleGetUnitByID(healerId);
	if(!healer)
		return false;
	const CSpell * spell = abilitySpell(*healer, BonusType::HEALER);
	if(!spell)
		return false;

	auto canHeal = [&](const battle::Unit * healed) { return canFirstAid(*healer, *healed); };

	const battle::Unit * healed = nullptr;
	if(healedId)
	{
		healed = battleGetUnitByID(*healedId);
		if(!healed || !canHeal(healed))
			return false;
	}
	else
	{
		// heal.lua findMostWounded: the first unit that lost the most health of its top creature
		int64_t mostLost = 0;
		for(const auto * unit : getUnitsIf([](const battle::Unit * u) { return u->alive(); }))
		{
			const int64_t lost = static_cast<int64_t>(unit->getMaxHealth()) - unit->getFirstHPleft();
			if(lost > mostLost && canHeal(unit))
			{
				mostLost = lost;
				healed = unit;
			}
		}
		if(!healed)
			return false;
	}

	spells::BattleCast cast(this, healer, spells::Mode::SPELL_LIKE_ATTACK, spell);
	cast.setSpellLevel(0);
	cast.cast(getServerCallback(), {battle::Destination(healed, healed->getPosition())});
	return true;
}

bool HypotheticBattle::applyCatapultShot(uint32_t catapultId)
{
	const auto * catapult = battleGetUnitByID(catapultId);
	if(!catapult || getAttackableWallParts().empty())
		return false;
	const auto ability = catapult->getBonus(Selector::type()(BonusType::CATAPULT));
	const CSpell * spell = abilitySpell(*catapult, BonusType::CATAPULT);
	if(!ability || !spell)
		return false;

	spells::BattleCast cast(this, catapult, spells::Mode::SPELL_LIKE_ATTACK, spell);
	cast.setSpellLevel(catapult->valOfBonuses(BonusType::CATAPULT_EXTRA_SHOTS, ability->subtype));
	cast.cast(getServerCallback(), {});
	return true;
}

PlayerColor HypotheticBattle::unitEffectiveOwner(const battle::Unit * unit) const
{
	return battleGetOwner(unit);
}

std::shared_ptr<StackWithBonuses> HypotheticBattle::getForUpdate(uint32_t id)
{
	auto iter = stackStates.find(id);

	if(iter == stackStates.end())
	{
		const battle::Unit * s = subject->battleGetUnitByID(id);

		auto ret = std::make_shared<StackWithBonuses>(this, s);
		stackStates[id] = ret;
		return ret;
	}
	else
	{
		return iter->second;
	}
}

battle::Units HypotheticBattle::getUnitsIf(const battle::UnitFilter & predicate) const
{
	// keep the real battle's order (the order the server keeps its stacks in): the turn queue breaks
	// ties between equal units by their place in this list, so the model has to see the same order
	battle::Units all = BattleProxy::getUnitsIf([](const battle::Unit *) { return true; });

	battle::Units ret;
	ret.reserve(all.size() + stackStates.size());

	std::set<uint32_t> known;
	for(auto unit : all)
	{
		known.insert(unit->unitId());
		auto changed = stackStates.find(unit->unitId());
		//unit was not changed, trust proxyed data
		const battle::Unit * current = changed == stackStates.end() ? unit : changed->second.get();
		if(predicate(current))
			ret.push_back(current);
	}

	// units that exist only in the model (summoned, cloned) come after, as the server appends new stacks
	for(const auto & id_unit : stackStates)
	{
		if(!known.count(id_unit.first) && predicate(id_unit.second.get()))
			ret.push_back(id_unit.second.get());
	}

	return ret;
}

BattleID HypotheticBattle::getBattleID() const
{
	return subject->getBattle()->getBattleID();
}

int32_t HypotheticBattle::getActiveStackID() const
{
	return activeUnitId;
}

void HypotheticBattle::collectEventTriggers(std::vector<EventTrigger> & pending, BattleEventType event, const battle::Unit * self, const battle::Unit * other) const
{
	auto add = [&pending, event, self, other](const std::shared_ptr<const Bonus> & bonus, int priority, const IBattleEventScript * script)
	{
		EventTrigger trigger;
		trigger.event = event;
		trigger.self = self->unitId();
		if(other)
			trigger.other = other->unitId();
		trigger.priority = priority;
		trigger.bonus = bonus;
		trigger.script = script;
		pending.push_back(trigger);
	};

	// predefined reactions name the event in their subtype and declare no priority
	// the list is built per call and its temporary pointer dies before the loop: keep the pointer in a local
	const auto predefined = self->getBonusesOfType(BonusType::ON_COMBAT_EVENT, BonusCustomSubtype(static_cast<int>(event)));
	for(const auto & bonus : *predefined)
		if(bonus->parameters)
			add(bonus, 0, nullptr);

	// keep the list pointer alive for the loop (see collectEventTriggers)
	const auto scripted = self->getBonusesOfType(BonusType::BATTLE_EVENT_TRIGGER);
	for(const auto & bonus : *scripted)
	{
		ScriptID scriptID = bonus->subtype.as<ScriptID>();
		if(!scriptID.hasValue())
			continue;
		const auto & script = LIBRARY->scriptTypes()->getById(scriptID);
		if(script.battleEventScript && script.battleEventScript->handlesEvent(*this, event))
			add(bonus, script.priority, script.battleEventScript.get());
	}
}

void HypotheticBattle::runEventTriggers(std::vector<EventTrigger> & pending, const BattleEventPayload & payload)
{
	std::ranges::stable_sort(pending, {}, &EventTrigger::priority);

	for(const auto & trigger : pending)
	{
		// an earlier reaction may have removed either unit, so both are looked up again
		const battle::Unit * self = battleGetUnitByID(trigger.self);
		if(!self)
			continue;
		const battle::Unit * other = trigger.other ? battleGetUnitByID(*trigger.other) : nullptr;

		if(!trigger.script)
		{
			// BattleActionProcessor::runPredefinedReaction
			const auto parameters = trigger.bonus->parameters->toCustom<BonusParametersOnCombatEvent>();
			for(const auto & effect : parameters.effects)
			{
				if(const auto * bonusEffect = std::get_if<BonusParametersOnCombatEvent::CombatEffectBonus>(&effect))
				{
					std::vector<Bonus> bonuses{*bonusEffect->bonus};
					if(bonusEffect->targetEnemy && other)
						addUnitBonus(other->unitId(), bonuses);
					if(!bonusEffect->targetEnemy)
						addUnitBonus(self->unitId(), bonuses);
				}
				if(const auto * spellEffect = std::get_if<BonusParametersOnCombatEvent::CombatEffectSpell>(&effect))
				{
					const CSpell * spell = spellEffect->spell.toSpell();
					spells::AbilityCaster caster(self, spellEffect->masteryLevel);
					spells::Target target;
					if(spellEffect->targetEnemy && other)
						target.emplace_back(other);
					if(!spellEffect->targetEnemy)
						target.emplace_back(self);
					spells::BattleCast cast(this, &caster, spells::Mode::PASSIVE, spell);
					auto mechanics = spell->battleMechanics(&cast);
					if(mechanics->canBeCastAt(target))
						cast.cast(getServerCallback(), target);
				}
			}
			continue;
		}

		JsonNode parameters;
		if(trigger.bonus->parameters)
			parameters = trigger.bonus->parameters->toCustom<JsonNode>();
		parameters["val"].Integer() = trigger.bonus->val;

		trigger.script->run(getServerCallback(), *this, trigger.event, self, other, parameters, payload);
	}
}

void HypotheticBattle::noteDeath(const battle::Unit * unit, const battle::Unit * killer, int64_t damage, int32_t killed)
{
	if(killed == 0)
		return;
	PendingDeath death{unit->unitId(), damage, killed, {}};
	collectEventTriggers(death.triggers, BattleEventType::UNIT_DEATH, unit, killer);
	pendingDeaths.push_back(std::move(death));
}

void HypotheticBattle::flushPendingDeaths()
{
	// a death reaction may kill more units, whose reactions run in the next batch
	for(int guard = 0; guard < 16 && !pendingDeaths.empty(); ++guard)
	{
		auto batch = std::exchange(pendingDeaths, {});
		BattleEventPayload payload;
		std::vector<EventTrigger> pending;
		for(const auto & death : batch)
		{
			const battle::Unit * unit = battleGetUnitByID(death.unit);
			if(!unit)
				continue;
			AttackedTarget target;
			target.unit = unit;
			target.damage = death.damage;
			target.killed = death.killed;
			payload.targets.push_back(target);
			pending.insert(pending.end(), death.triggers.begin(), death.triggers.end());
		}
		runEventTriggers(pending, payload);
	}
	pendingDeaths.clear();
}

void HypotheticBattle::nextRound()
{
	// as BattleInfo::nextRound: each side may cast again in the new round
	castCountersReset = true;
	castSpellsInModel.clear();

	// the first round starts right after pre-battle effects, which keep their full duration
	const bool isFirstRound = getRound() == 0;
	roundsInModel++;

	std::vector<uint32_t> ids;
	for(auto unit : getUnitsIf([](const battle::Unit *) { return true; }))
		ids.push_back(unit->unitId());

	for(auto id : ids)
	{
		auto forUpdate = getForUpdate(id);
		if(!isFirstRound)
			forUpdate->reduceDurations();
		// BattleInfo::nextRound starts the new round for every unit, a dead one too
		forUpdate->afterNewRound();
	}

	// as BattleInfo::nextRound and BattleFlowProcessor::startNextRound: spell obstacles count down,
	// and those whose time ran out are removed
	std::vector<uint32_t> timed;
	for(const auto & obstacle : getAllObstacles())
		if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get()))
			if(spellObstacle->turnsRemaining > 0)
				timed.push_back(spellObstacle->uniqueID);
	for(auto obstacleId : timed)
		spellObstacleForUpdate(obstacleId)->battleTurnPassed();
	std::vector<uint32_t> expired;
	for(const auto & obstacle : getAllObstacles())
		if(const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get()))
			if(spellObstacle->turnsRemaining == 0)
				expired.push_back(spellObstacle->uniqueID);
	for(auto obstacleId : expired)
		removeObstacle(obstacleId);

	// as BattleFlowProcessor::removeGhosts before the next unit acts: an expired clone leaves the battle
	for(auto id : ids)
		if(getForUpdate(id)->ghostPending)
			removeUnit(id);
}

int32_t HypotheticBattle::getRound() const
{
	return BattleProxy::getRound() + roundsInModel;
}

int32_t HypotheticBattle::getEnchanterCounter(BattleSide side) const
{
	return std::max(0, BattleProxy::getEnchanterCounter(side) - roundsInModel);
}

void HypotheticBattle::nextTurn(uint32_t unitId, BattleUnitTurnReason reason)
{
	activeUnitId = unitId;
	auto unit = getForUpdate(unitId);

	unit->removeUnitBonus(Bonus::UntilGetsTurn);

	unit->afterGetsTurn(reason);
}

void HypotheticBattle::addUnit(uint32_t id, const JsonNode & data)
{
	battle::UnitInfo info;
	info.load(id, data);
	auto newUnit = std::make_shared<StackWithBonuses>(this, info);
	stackStates[newUnit->unitId()] = newUnit;
	if(newUnit->hasBonusOfType(BonusType::SPELL_RESISTANCE_AURA))
		keepAllUnitsForResistanceAura();
}

void HypotheticBattle::moveUnit(uint32_t id, const BattleHex & destination)
{
	std::shared_ptr<StackWithBonuses> changed = getForUpdate(id);
	changed->position = destination;
	// bonuses bound to hexes change with the position: the unit's bonus cache must not keep the old values
	changed->treeVersionLocal++;
}

void HypotheticBattle::updateUnit(uint32_t id, const JsonNode & data, int64_t healthDelta)
{
	std::shared_ptr<StackWithBonuses> changed = getForUpdate(id);
	const bool wasAlive = changed->alive();

	changed->load(data);

	if(healthDelta < 0)
	{
		changed->removeUnitBonus(Bonus::UntilBeingAttacked);
	}

	unitStateChanged(id, wasAlive);
}

void HypotheticBattle::unitStateChanged(uint32_t id, bool wasAlive)
{
	std::shared_ptr<StackWithBonuses> changed = getForUpdate(id);
	const bool killed = wasAlive && !changed->alive();
	const bool resurrected = !wasAlive && changed->alive();

	if(killed && changed->cloneID >= 0)
	{
		//remove clone as well
		getForUpdate(changed->cloneID)->makeGhost();
		changed->cloneID = -1;
	}

	if(resurrected || killed)
	{
		//removing all spells effects; persistent effects, such as DISRUPTING_RAY, survive death
		changed->removeUnitBonus([](const Bonus * b)
		{
			return b->source == BonusSource::SPELL_EFFECT && !b->sid.as<SpellWithMasteryID>().getSpellID().toSpell()->isPersistent();
		});
		bonusTreeVersion++;
	}

	if(!changed->alive() && changed->isClone())
	{
		for(auto unit : getUnitsIf([id](const battle::Unit * u) { return u->acquireState()->cloneID == static_cast<int32_t>(id); }))
			getForUpdate(unit->unitId())->cloneID = -1;
	}
}

void HypotheticBattle::removeGhosts()
{
	std::vector<uint32_t> pending;
	for(const auto * unit : getUnitsIf([](const battle::Unit *) { return true; }))
	{
		auto state = getForUpdate(unit->unitId());
		if(state->ghostPending && !state->ghost)
			pending.push_back(unit->unitId());
	}
	for(auto id : pending)
		removeUnit(id);
}

void HypotheticBattle::removeUnit(uint32_t id)
{
	std::set<uint32_t> ids;
	ids.insert(id);

	while(!ids.empty())
	{
		auto toRemoveId = *ids.begin();

		auto toRemove = getForUpdate(toRemoveId);

		if(!toRemove->ghost)
		{
			toRemove->onRemoved();

			//TODO: emulate detachFromAll() somehow

			//stack may be removed instantly (not being killed first)
			//handle clone remove also here
			if(toRemove->cloneID >= 0)
			{
				ids.insert(toRemove->cloneID);
				toRemove->cloneID = -1;
			}

			//cleanup remaining clone links if any
			for(auto unit : getUnitsIf([toRemoveId](const battle::Unit * u) { return u->acquireState()->cloneID == toRemoveId; }))
				getForUpdate(unit->unitId())->cloneID = -1;
		}

		ids.erase(toRemoveId);
	}
}

void HypotheticBattle::addUnitBonus(uint32_t id, const std::vector<Bonus> & bonus)
{
	getForUpdate(id)->addUnitBonus(bonus);
	bonusTreeVersion++;
}

void HypotheticBattle::updateUnitBonus(uint32_t id, const std::vector<Bonus> & bonus)
{
	getForUpdate(id)->updateUnitBonus(bonus);
	bonusTreeVersion++;
}

void HypotheticBattle::removeUnitBonus(uint32_t id, const std::vector<Bonus> & bonus)
{
	getForUpdate(id)->removeUnitBonus(bonus);
	bonusTreeVersion++;
}

EWallState HypotheticBattle::getWallState(EWallPart partOfWall) const
{
	return vstd::find_or(wallStates, partOfWall, BattleProxy::getWallState(partOfWall));
}

void HypotheticBattle::setWallState(EWallPart partOfWall, EWallState state)
{
	wallStates[partOfWall] = state;
}

EGateState HypotheticBattle::getGateState() const
{
	return gateState.value_or(BattleProxy::getGateState());
}

void HypotheticBattle::setGateState(EGateState state)
{
	gateState = state;
}

void HypotheticBattle::updateGateState()
{
	// BattleProcessor::checkBattleStateChanges: only a town with walls has a gate that moves
	if(battleGetFortifications().wallsHealth <= 0)
		return;

	// BattleProcessor::updateGateState
	const bool hasForceFieldOnBridge = !battleGetAllObstaclesOnPos(BattleHex(BattleHex::GATE_BRIDGE), true).empty();
	const bool hasStackAtGateInner = battleGetUnitByPos(BattleHex(BattleHex::GATE_INNER), false) != nullptr;
	const bool hasStackAtGateOuter = battleGetUnitByPos(BattleHex(BattleHex::GATE_OUTER), false) != nullptr;
	const bool hasStackAtGateBridge = battleGetUnitByPos(BattleHex(BattleHex::GATE_BRIDGE), false) != nullptr;
	const bool hasWideMoat = vstd::contains_if(battleGetAllObstaclesOnPos(BattleHex(BattleHex::GATE_BRIDGE), false), [](const std::shared_ptr<const CObstacleInstance> & obst)
	{
		return obst->obstacleType == CObstacleInstance::MOAT;
	});

	EGateState state = getGateState();
	if(battleGetWallState(EWallPart::GATE) == EWallState::DESTROYED)
		state = EGateState::DESTROYED;
	else if(state == EGateState::OPENED)
	{
		const bool hasStackOnLongBridge = hasStackAtGateBridge && hasWideMoat;
		const bool gateCanClose = !hasStackAtGateInner && !hasStackAtGateOuter && !hasStackOnLongBridge;
		state = gateCanClose ? EGateState::CLOSED : EGateState::OPENED;
	}
	else // CLOSED or BLOCKED
	{
		const bool gateBlocked = hasForceFieldOnBridge || hasStackAtGateBridge;
		state = gateBlocked ? EGateState::BLOCKED : EGateState::CLOSED;
	}

	if(state != getGateState())
		gateState = state;
}

IBattleInfo::ObstacleCList HypotheticBattle::getAllObstacles() const
{
	if(localObstacles)
		return *localObstacles;
	return BattleProxy::getAllObstacles();
}

IBattleInfo::ObstacleCList & HypotheticBattle::obstaclesForUpdate()
{
	if(!localObstacles)
		localObstacles = BattleProxy::getAllObstacles();
	return *localObstacles;
}

std::shared_ptr<SpellCreatedObstacle> HypotheticBattle::spellObstacleForUpdate(uint32_t id)
{
	for(auto & obstacle : obstaclesForUpdate())
	{
		if(obstacle->uniqueID != static_cast<si32>(id))
			continue;
		const auto * spellObstacle = dynamic_cast<const SpellCreatedObstacle *>(obstacle.get());
		if(!spellObstacle)
			return nullptr;
		// the live battle's obstacle is shared with every other model, so it is copied before a change
		auto copy = std::make_shared<SpellCreatedObstacle>(*spellObstacle);
		obstacle = copy;
		return copy;
	}
	return nullptr;
}

void HypotheticBattle::addObstacle(const ObstacleChanges & changes)
{
	auto obstacle = std::make_shared<SpellCreatedObstacle>();
	obstacle->fromInfo(changes);
	obstaclesForUpdate().push_back(obstacle);
}

void HypotheticBattle::updateObstacle(const ObstacleChanges& changes)
{
	// as BattleInfo::updateObstacle: only the "revealed" property changes
	SpellCreatedObstacle changed;
	changed.fromInfo(changes);
	if(auto obstacle = spellObstacleForUpdate(changes.id))
		obstacle->revealed = changed.revealed;
}

void HypotheticBattle::removeObstacle(uint32_t id)
{
	auto & obstacles = obstaclesForUpdate();
	vstd::erase_if(obstacles, [id](const std::shared_ptr<const CObstacleInstance> & o) { return o->uniqueID == static_cast<si32>(id); });
}

bool HypotheticBattle::moveUnitAlongPath(uint32_t id, const BattleHex & destination)
{
	auto unit = getForUpdate(id);
	const BattleHex start = unit->getPosition();
	BattleHex dest = destination;
	if(start == dest)
		return true;

	auto accessibility = getAccessibility(unit.get());
	BattleHexArray passed;
	// obstacles on the starting position are ignored
	passed.insert(start);
	if(unit->doubleWide())
		passed.insert(unit->occupiedHex());

	// a double wide unit may stand on the destination with its other half
	if(unit->doubleWide() && !accessibility.accessible(dest, unit.get()))
	{
		BattleHex shifted = dest.cloneInDirection(unit->headDirection(), false);
		if(accessibility.accessible(shifted, unit.get()))
			dest = shifted;
	}

	auto [path, pathDistance] = getPath(start, dest, unit.get());
	// the server accepts only a move to a hex within the unit's reach; a search may still try another one,
	// planned in another state of the battle, and then the move fails
	{
		const auto reachability = getReachability(unit.get());
		if(!reachability.isReachable(dest) || reachability.distances.at(dest.toInt()) > static_cast<uint32_t>(unit->getMovementRange(0)))
			return false;
	}
	bool movementSuccess = true;

	// BattleActionProcessor::moveStack: a defender may use the gate while it is neither destroyed nor blocked
	EGateState gate = getGateState();
	const bool canUseGate = battleGetFortifications().wallsHealth > 0 && unit->controllingSide() == BattleSide::DEFENDER
		&& gate != EGateState::DESTROYED && gate != EGateState::BLOCKED;

	const bool hasWideMoat = vstd::contains_if(battleGetAllObstaclesOnPos(BattleHex(BattleHex::GATE_BRIDGE), false), [](const std::shared_ptr<const CObstacleInstance> & obst)
	{
		return obst->obstacleType == CObstacleInstance::MOAT;
	});

	auto isGateDrawbridgeHex = [hasWideMoat](const BattleHex & hex)
	{
		return (hasWideMoat && hex == BattleHex::GATE_BRIDGE) || hex == BattleHex::GATE_OUTER || hex == BattleHex::GATE_INNER;
	};

	if(unit->hasBonusOfType(BonusType::FLYING))
	{
		// a flying defender that lands in the gate opens it
		const BattleHex otherHex = unit->doubleWide() ? unit->occupiedHex(dest) : BattleHex();
		if(canUseGate && gate != EGateState::OPENED && (isGateDrawbridgeHex(dest) || (otherHex.isValid() && isGateDrawbridgeHex(otherHex))))
			setGateState(EGateState::OPENED);
		moveUnit(id, dest);
	}
	else
	{
		const int range = unit->getMovementRange(0);
		const int tilesToMove = std::max<int>(static_cast<int>(path.size()) - range, 0);
		int movementsLeft = static_cast<int>(path.size()) - 1;
		path.insert(start);

		// where on the way the gate opens and where it may close again, as the server finds them
		BattleHex openGateAtHex;
		BattleHex gateMayCloseAtHex;
		if(canUseGate)
		{
			for(int i = static_cast<int>(path.size()) - 1; i >= 0; i--)
			{
				auto needOpenGates = [hasWideMoat, i, &path](const BattleHex & hex)
				{
					if(hasWideMoat && hex == BattleHex::GATE_BRIDGE)
						return true;
					if(hex == BattleHex::GATE_BRIDGE && i - 1 >= 0 && path[i - 1] == BattleHex::GATE_OUTER)
						return true;
					return hex == BattleHex::GATE_OUTER || hex == BattleHex::GATE_INNER;
				};

				const BattleHex hex = path[i];
				if(!openGateAtHex.isValid() && gate != EGateState::OPENED)
				{
					if(needOpenGates(hex) || needOpenGates(unit->occupiedHex(hex)))
						openGateAtHex = i + 1 < static_cast<int>(path.size()) ? path[i + 1] : start;

					// the gate may open and then close during the move, but not the other way around
					if(openGateAtHex.isValid())
						gate = EGateState::OPENED;
				}

				if(!gateMayCloseAtHex.isValid() && gate != EGateState::CLOSED)
				{
					if(hex == BattleHex::GATE_INNER && i - 1 >= 0 && path[i - 1] != BattleHex::GATE_OUTER)
						gateMayCloseAtHex = path[i - 1];
					if(hasWideMoat)
					{
						if(hex == BattleHex::GATE_BRIDGE && i - 1 >= 0 && path[i - 1] != BattleHex::GATE_OUTER)
							gateMayCloseAtHex = path[i - 1];
						else if(hex == BattleHex::GATE_OUTER && i - 1 >= 0 && path[i - 1] != BattleHex::GATE_INNER && path[i - 1] != BattleHex::GATE_BRIDGE)
							gateMayCloseAtHex = path[i - 1];
					}
					else if(hex == BattleHex::GATE_OUTER && i - 1 >= 0 && path[i - 1] != BattleHex::GATE_INNER)
						gateMayCloseAtHex = path[i - 1];
				}
			}
		}

		// the obstacles that this model sees: our side's view, with what the model changed
		auto obstacleOn = [this](const BattleHex & hex)
		{
			return hex.isValid() && !battleGetAllObstaclesOnPos(hex, false).empty();
		};

		while(movementSuccess)
		{
			if(movementsLeft < tilesToMove)
				break;
			bool gateStateChanging = false;
			// the gate opens before the first step when the unit stands right in front of it
			if(openGateAtHex.isValid() && openGateAtHex == start)
				gateStateChanging = true;
			else
			{
				BattleHex reached;
				for(bool obstacleHit = false; !obstacleHit && !gateStateChanging && movementsLeft >= tilesToMove; --movementsLeft)
				{
					const BattleHex hex = path[movementsLeft];
					reached = hex;
					if((openGateAtHex.isValid() && openGateAtHex == hex) || (gateMayCloseAtHex.isValid() && gateMayCloseAtHex == hex))
						gateStateChanging = true;
					// a walk onto something ends this part of the movement, and that obstacle is checked
					if(obstacleOn(hex) || (unit->doubleWide() && obstacleOn(unit->occupiedHex(hex))))
						obstacleHit = true;
					if(!obstacleHit)
						passed.insert(hex);
				}
				if(reached.isValid())
					moveUnit(id, reached);
			}

			// the destination is handled below, as on the server
			if(unit->getPosition() == dest)
				break;
			if(start != unit->getPosition())
			{
				movementSuccess &= handleObstacleTriggersForUnit(*getServerCallback(), *unit, passed);
				passed.insert(unit->getPosition());
				if(unit->doubleWide())
					passed.insert(unit->occupiedHex());
			}
			if(gateStateChanging)
			{
				if(unit->getPosition() == openGateAtHex)
				{
					openGateAtHex = BattleHex();
					// only a unit that is still alive opens the gate
					if(unit->alive())
						setGateState(EGateState::OPENED);
				}
				else if(unit->getPosition() == gateMayCloseAtHex)
				{
					gateMayCloseAtHex = BattleHex();
					updateGateState();
				}
			}
		}
	}

	if(LIBRARY->engineSettings()->getBoolean(EGameSettings::COMBAT_ONE_HEX_TRIGGERS_OBSTACLES))
	{
		if(dest == battle::Unit::occupiedHex(start, unit->doubleWide(), unit->unitSide())
			|| start == battle::Unit::occupiedHex(dest, unit->doubleWide(), unit->unitSide()))
			passed.clear();
	}
	// the obstacle on the final position affects flying and walking units alike
	movementSuccess &= handleObstacleTriggersForUnit(*getServerCallback(), *unit, passed);
	return movementSuccess && unit->alive();
}

void HypotheticBattle::defendUnit(uint32_t id)
{
	auto unit = getForUpdate(id);
	auto defenceBonus = [](BonusValueType valueType, int value)
	{
		Bonus b(BonusDuration::STACK_GETS_TURN, BonusType::PRIMARY_SKILL, BonusSource::OTHER, value, BonusSourceID(), BonusSubtypeID(PrimarySkill::DEFENSE));
		b.valType = valueType;
		return b;
	};
	const Bonus stance = defenceBonus(BonusValueType::ADDITIVE_VALUE, unit->valOfBonuses(BonusType::DEFENSIVE_STANCE));
	const Bonus percentage = defenceBonus(BonusValueType::PERCENT_TO_ALL, 20);

	auto defence = unit->getBonuses(Selector::typeSubtype(BonusType::PRIMARY_SKILL, BonusSubtypeID(PrimarySkill::DEFENSE)));
	BonusList withDefend = *defence;
	withDefend.push_back(std::make_shared<Bonus>(percentage));
	withDefend.push_back(std::make_shared<Bonus>(stance));

	std::vector<Bonus> bonuses;
	// 20% of a defence below 5 rounds down to nothing, so such a unit gets one point instead
	if(withDefend.totalValue() == defence->totalValue())
		bonuses = {defenceBonus(BonusValueType::ADDITIVE_VALUE, 1), stance};
	else
		bonuses = {percentage, stance};
	Bonus defending(BonusDuration::STACK_GETS_TURN, BonusType::UNIT_DEFENDING, BonusSource::OTHER, 0, BonusSourceID());
	bonuses.push_back(defending);

	unit->addUnitBonus(bonuses);
	unit->setTurnStatus(battle::UnitTurnStatus::DEFENDED);
	triggerObstaclesUnder(id);
}

void HypotheticBattle::castAfterAttack(uint32_t attackerId, uint32_t defenderId, bool ranged)
{
	const battle::Unit * attacker = battleGetUnitByID(attackerId);
	const battle::Unit * defender = battleGetUnitByID(defenderId);
	if(!attacker || !defender || !attacker->alive() || !defender->alive())
		return;

	constexpr BonusType attackMode = BonusType::SPELL_AFTER_ATTACK;
	TConstBonusListPtr spells = attacker->getBonuses(Selector::type()(attackMode));
	if(spells->empty())
		return;

	// BattleActionProcessor::getSpellsForAttackCasting: spells without a layer always, then the first layer whose
	// spells are not all on the defender yet, or the last layer
	std::set<SpellID> spellsToCast;
	std::map<int, std::vector<std::shared_ptr<Bonus>>> layers;
	for(const auto & bonus : *spells)
	{
		int layer = bonus->parameters ? bonus->parameters->toVector()[2] : -1;
		vstd::amax(layer, -1);
		layers[layer].push_back(bonus);
	}
	auto addLayer = [&](int layer)
	{
		for(const auto & bonus : layers[layer])
			if(bonus->subtype.as<SpellID>() != SpellID())
				spellsToCast.insert(bonus->subtype.as<SpellID>());
	};
	if(layers.count(-1))
	{
		addLayer(-1);
		layers.erase(-1);
	}
	// CStack::activeSpells, on the defender as it is in this battle
	std::vector<SpellID> activeSpells;
	auto spellEffects = defender->getBonuses(Selector::sourceType()(BonusSource::SPELL_EFFECT).And(CSelector([](const Bonus * b)
	{
		const auto * spell = b->sid.as<SpellWithMasteryID>().getSpellID().toSpell();
		return b->type != BonusType::NONE && spell && !spell->isAdventure();
	})));
	for(const auto & effect : *spellEffects)
		activeSpells.push_back(effect->sid.as<SpellWithMasteryID>().getSpellID());
	for(const auto & [layer, bonuses] : layers)
	{
		const bool applied = std::all_of(bonuses.begin(), bonuses.end(), [&](const std::shared_ptr<Bonus> & bonus)
		{
			return vstd::contains(activeSpells, bonus->subtype.as<SpellID>());
		});
		if(!applied || layer == layers.rbegin()->first)
		{
			addLayer(layer);
			break;
		}
	}

	// BattleActionProcessor::attackCasting
	for(const SpellID & spellID : spellsToCast)
	{
		if(!defender->alive())
			return;
		bool castMe = false;
		int32_t spellLevel = 0;
		// keep the list pointer alive for the loop (see collectEventTriggers)
		const auto attackBonuses = attacker->getBonuses(Selector::typeSubtype(attackMode, BonusSubtypeID(spellID)));
		for(const auto & bonus : *attackBonuses)
		{
			int meleeRanged = -1;
			if(bonus->parameters)
			{
				vstd::amax(spellLevel, bonus->parameters->toVector()[0]);
				meleeRanged = bonus->parameters->toVector()[1];
			}
			if(meleeRanged == -1 || meleeRanged == 0 || (meleeRanged == 1 && ranged) || (meleeRanged == 2 && !ranged))
				castMe = true;
		}
		int chance = attacker->valOfBonuses(Selector::typeSubtype(attackMode, BonusSubtypeID(spellID)));
		vstd::amin(chance, 100);

		const CSpell * spell = spellID.toSpell();
		spells::AbilityCaster caster(attacker, spellLevel);
		spells::Target target;
		target.emplace_back(defender);
		spells::BattleCast parameters(this, &caster, spells::Mode::PASSIVE, spell);
		if(!spell->battleMechanics(&parameters)->canBeCastAt(target))
			continue;
		// the server rolls the chance even when the spell is not for this kind of attack
		if(!getServerCallback()->rollCombatAbility(*this, *attacker, chance))
			continue;
		if(castMe)
			parameters.cast(getServerCallback(), target);
	}
}

void HypotheticBattle::regenerateUnit(uint32_t id)
{
	auto unit = getForUpdate(id);
	if(!unit->alive() || unit->waited() || !unit->hasBonusOfType(BonusType::HP_REGENERATION))
		return;

	// the health bonus may have dropped below the health the unit has: then nothing is restored
	const int32_t lostHealth = static_cast<int32_t>(unit->getMaxHealth()) - unit->getFirstHPleft();
	if(lostHealth <= 0)
		return;

	int64_t toHeal = std::min(lostHealth, unit->valOfBonuses(BonusType::HP_REGENERATION));
	if(toHeal > 0)
		unit->heal(toHeal, EHealLevel::HEAL, EHealPower::PERMANENT);
}

namespace
{
bool bindingBroken(const HypotheticBattle & battle, const battle::Unit & unit)
{
	// as BattleFlowProcessor::tryUnbindStack: each binder must be alive and adjacent
	const auto adjacent = battle.battleAdjacentUnits(&unit);
	// keep the list pointer alive for the loop (see collectEventTriggers)
	const auto bindings = unit.getBonusesOfType(BonusType::BIND_EFFECT);
	for(const auto & b : *bindings)
	{
		if(!b->parameters)
			return false;
		const auto * binder = battle.battleGetUnitByID(b->parameters->toNumber());
		if(binder && vstd::contains(adjacent, binder))
			return false;
	}
	return true;
}
}

void HypotheticBattle::removeBrokenBindings()
{
	std::vector<uint32_t> freed;
	for(const auto * unit : getUnitsIf([](const battle::Unit * u) { return u->alive() && u->hasBonusOfType(BonusType::BIND_EFFECT); }))
		if(bindingBroken(*this, *unit))
			freed.push_back(unit->unitId());

	for(auto id : freed)
	{
		getForUpdate(id)->removeUnitBonus(Selector::type()(BonusType::BIND_EFFECT));
		bonusTreeVersion++;
	}
}

void HypotheticBattle::startUnitTurn(uint32_t id)
{
	auto unit = getForUpdate(id);
	if(!unit->alive())
		return;

	if(unit->hasBonusOfType(BonusType::BIND_EFFECT) && bindingBroken(*this, *unit))
	{
		unit->removeUnitBonus(Selector::type()(BonusType::BIND_EFFECT));
		bonusTreeVersion++;
	}

	// poison: the health bonus of the spell drops by 10 more each turn, down to the limit of the POISON ability
	if(unit->hasBonusOfType(BonusType::POISON) && !unit->waited())
	{
		const auto poisonHealth = Selector::source(BonusSource::SPELL_EFFECT, BonusSourceID(SpellID(SpellID::POISON)))
			.And(Selector::type()(BonusType::STACK_HEALTH));
		if(auto b = unit->getBonus(poisonHealth))
		{
			const int32_t val = std::max(b->val - 10, -unit->valOfBonuses(BonusType::POISON));
			if(val < b->val)
			{
				Bonus changed(*b);
				changed.val = val;
				unit->removeUnitBonus(poisonHealth);
				unit->addUnitBonus({changed});
				bonusTreeVersion++;
			}
		}
	}

	// mana drain: once a round from the hero opposing the player that controls the unit (a hypnotized unit drains
	// its own hero's side)
	if(unit->hasBonusOfType(BonusType::MANA_DRAIN) && !unit->drainedMana)
	{
		const BattleSide opponent = otherSide(unit->controllingSide());
		// battleHasHero, not getSideHero: the enemy hero object is hidden from the player, its mana is not
		if(battleHasHero(opponent))
		{
			const int32_t drained = std::min(unit->valOfBonuses(BonusType::MANA_DRAIN), getHeroMana(opponent));
			if(drained > 0)
			{
				unit->drainedMana = true;
				heroManaSpent[opponent] += drained;
			}
		}
	}
}

void HypotheticBattle::triggerObstaclesUnder(uint32_t id)
{
	auto unit = getForUpdate(id);
	handleObstacleTriggersForUnit(*getServerCallback(), *unit);
}

uint32_t HypotheticBattle::nextUnitId() const
{
	return nextId++;
}

int64_t HypotheticBattle::getActualDamage(const DamageRange & damage, int32_t attackerCount, vstd::RNG & rng) const
{
	return (damage.min + damage.max) / 2;
}

std::vector<SpellID> HypotheticBattle::getUsedSpells(BattleSide side) const
{
	std::vector<SpellID> used = subject->getBattle()->getUsedSpells(side);
	if(auto it = usedSpellsInModel.find(side); it != usedSpellsInModel.end())
		used.insert(used.end(), it->second.begin(), it->second.end());
	return used;
}

int32_t HypotheticBattle::getCastSpells(BattleSide side) const
{
	// the server sets the counter to 0 at every new round (BattleInfo::nextRound)
	const int32_t real = castCountersReset ? 0 : BattleProxy::getCastSpells(side);
	return real + vstd::find_or(castSpellsInModel, side, 0);
}

int32_t HypotheticBattle::getHeroMana(BattleSide side) const
{
	return std::max(0, BattleProxy::getHeroMana(side) - vstd::find_or(heroManaSpent, side, 0));
}

const CArmedInstance * HypotheticBattle::getSideArmy(BattleSide side) const
{
	if(!battleDoWeKnowAbout(side))
		return nullptr;
	return BattleProxy::getSideArmy(side);
}

const CGHeroInstance * HypotheticBattle::getSideHero(BattleSide side) const
{
	if(!battleDoWeKnowAbout(side))
		return nullptr;
	return BattleProxy::getSideHero(side);
}

bool HypotheticBattle::battleHasHero(BattleSide side) const
{
	return subject->battleHasHero(side);
}

InfoAboutHero HypotheticBattle::battleGetHeroInfo(BattleSide side) const
{
	return subject->battleGetHeroInfo(side);
}

void HypotheticBattle::recordPack(CPackForClient & pack)
{
	// the hero's own state, as GameStatePackVisitor::visitSetMana and visitBattleSpellCast change it on the server
	if(auto * setMana = dynamic_cast<SetMana *>(&pack))
	{
		for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			const auto * hero = getSideHero(side);
			if(!hero || hero->id != setMana->hid)
				continue;
			const int32_t before = getHeroMana(side);
			const int32_t after = std::max(0, setMana->mode == ChangeValueMode::ABSOLUTE ? setMana->val : before + setMana->val);
			heroManaSpent[side] += before - after;
		}
	}
	else if(auto * spellCast = dynamic_cast<BattleSpellCast *>(&pack))
	{
		if(spellCast->castByHero && spellCast->side != BattleSide::NONE)
		{
			castSpellsInModel[spellCast->side]++;
			usedSpellsInModel[spellCast->side].push_back(spellCast->spellID);

			// mana the opponent's familiars channel: the spell mechanics give it to a hero this view knows
			// with SetMana, and report it here for a hero it does not see
			const BattleSide opponent = otherSide(spellCast->side);
			if(spellCast->manaGained > 0 && !battleDoWeKnowAbout(opponent))
				heroManaSpent[opponent] -= spellCast->manaGained;
		}
	}
}

int32_t HypotheticBattle::hiddenHeroSpellCost(const spells::Spell * spell, const spells::Caster * caster) const
{
	int32_t manaReduction = 0;
	int32_t manaIncrease = 0;
	for(const auto * unit : battleGetAllUnits())
	{
		if(unit->unitOwner() == caster->getCasterOwner())
			vstd::amax(manaReduction, unit->valOfBonuses(BonusType::CHANGES_SPELL_COST_FOR_ALLY));
		else
			vstd::amax(manaIncrease, unit->valOfBonuses(BonusType::CHANGES_SPELL_COST_FOR_ENEMY));
	}
	return std::max(0, spell->getCost(caster->getSpellSchoolLevel(spell)) - manaReduction + manaIncrease);
}

void HypotheticBattle::evaluateCast(spells::BattleCast & cast, const battle::Target & target)
{
	if(cast.getMode() == spells::Mode::HERO)
	{
		const auto * caster = cast.getCaster();
		const auto * spell = cast.getSpell();
		const BattleSide side = playerToSide(caster->getCasterOwner());
		const auto * hero = dynamic_cast<const CGHeroInstance *>(caster);

		// the mana the cast costs: a hero's as the engine counts it; a guess of a hidden hero sets its own price
		// (hiddenHeroSpellCost)
		std::optional<int32_t> ownCost;
		if(!hero)
			ownCost = caster->getOwnSpellCost(spell);
		const int32_t spellCost = hero ? battleGetSpellCost(spell, hero) : ownCost.value_or(0);
		if(hero || ownCost)
			caster->spendMana(getServerCallback(), spellCost);

		// the mana the opponent's familiars channel to their hero
		const BattleSide opponent = otherSide(side);
		int32_t manaGained = 0;
		if(battleHasHero(opponent))
		{
			const PlayerColor opponentPlayer = sideToPlayer(opponent);
			int32_t manaChannel = 0;
			for(const auto * stack : battleGetAllStacks(true))
			{
				// a hypnotized familiar channels mana to the player controlling it
				if(battleGetOwner(stack) == opponentPlayer && stack->alive())
					vstd::amax(manaChannel, stack->valOfBonuses(BonusType::MANA_CHANNELING));
			}
			manaGained = (manaChannel * spellCost) / 100;
		}

		// the cast counts for the round; recordPack gives the channelled mana to an opponent hero this view does not see
		BattleSpellCast sc;
		sc.battleID = getBattle()->getBattleID();
		sc.side = side;
		sc.spellID = spell->getId();
		sc.castByHero = true;
		sc.activeCast = true;
		sc.manaGained = manaGained;
		getServerCallback()->apply(sc);

		// and to an opponent hero it sees, as the engine does with SetMana
		if(manaGained > 0 && battleDoWeKnowAbout(opponent))
			if(const auto * receiver = battleGetFightingHero(opponent))
				receiver->spendMana(getServerCallback(), -manaGained);
	}

	cast.castEval(getServerCallback(), target);
}

int3 HypotheticBattle::getLocation() const
{
	// TODO
	return int3(-1, -1, -1);
}

BattleLayout HypotheticBattle::getLayout() const
{
	return subject->getBattle()->getLayout();
}

int32_t HypotheticBattle::getTreeVersion() const
{
	return getBonusBearer()->getTreeVersion() + bonusTreeVersion;
}

ServerCallback * HypotheticBattle::getServerCallback()
{
	return serverCallback.get();
}

const scripting::Pool & HypotheticBattle::getScriptContextPool() const
{
	return subject->getBattle()->getScriptContextPool();
}

void HypotheticBattle::makeWait(const battle::Unit * activeStack)
{
	auto unit = getForUpdate(activeStack->unitId());

	resetActiveUnit();
	unit->setTurnStatus(battle::UnitTurnStatus::WAITING);
}

HypotheticBattle::HypotheticServerCallback::HypotheticServerCallback(HypotheticBattle * owner_)
	:owner(owner_)
{
}

void HypotheticBattle::HypotheticServerCallback::complain(const std::string & problem)
{
	logAi->error(problem);
}

bool HypotheticBattle::HypotheticServerCallback::describeChanges() const
{
	return false;
}

vstd::RNG * HypotheticBattle::HypotheticServerCallback::getRNG()
{
	return owner->externalRng ? owner->externalRng : &rngStub;
}

bool HypotheticBattle::HypotheticServerCallback::rollCombatAbility(const IBattleInfoCallback &, const battle::Unit &, int percentageChance)
{
	if(owner->externalRng)
	{
		// GameRandomizer::rollCombatAbility, without its per-army bias
		if(percentageChance <= 0)
			return false;
		if(percentageChance >= 100)
			return true;
		return owner->externalRng->nextInt(1, 100) <= percentageChance;
	}
	// same averaging the RNG stub does - the hypothetical battle must stay deterministic
	return percentageChance >= 50;
}

void HypotheticBattle::HypotheticServerCallback::apply(CPackForClient & pack)
{
	// battle-wide bonuses from battle event scripts rely on limiters, which hypothetical units do not evaluate
	if(dynamic_cast<GiveBonus *>(&pack))
		return;

	if(dynamic_cast<SetMana *>(&pack) || dynamic_cast<BattleSpellCast *>(&pack))
	{
		owner->recordPack(pack);
		return;
	}

	logAi->error("Package of type %s is not allowed in battle evaluation", typeid(pack).name());
}

void HypotheticBattle::HypotheticServerCallback::apply(BattleLogMessage & pack)
{
	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

void HypotheticBattle::HypotheticServerCallback::apply(BattleStackMoved & pack)
{
	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

void HypotheticBattle::HypotheticServerCallback::apply(BattleUnitsChanged & pack)
{
	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

void HypotheticBattle::HypotheticServerCallback::apply(SetStackEffect & pack)
{
	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

void HypotheticBattle::HypotheticServerCallback::apply(StacksInjured & pack)
{
	// ServerSpellCastEnvironment::apply: a unit killed by a spell or a script gets its death reactions
	for(const auto & casualty : pack.stacks)
		if(casualty.killed() && casualty.killedAmount > 0)
			if(const auto * unit = owner->battleGetUnitByID(casualty.stackAttacked))
				owner->noteDeath(unit, owner->battleGetUnitByID(casualty.attackerID), casualty.damageAmount, casualty.killedAmount);

	// GameStatePackVisitor::visitStacksInjured: damage by a spell, an obstacle or a script is indirect damage
	for(const auto & attackInfo : pack.stacks)
		owner->getForUpdate(attackInfo.stackAttacked)->removeUnitBonus(Bonus::UntilTakingIndirectDamage);
	owner->bonusTreeVersion++;

	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

void HypotheticBattle::HypotheticServerCallback::apply(BattleObstaclesChanged & pack)
{
	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

void HypotheticBattle::HypotheticServerCallback::apply(CatapultAttack & pack)
{
	BattleStatePackVisitor visitor(*owner);
	pack.visit(visitor);
}

HypotheticBattle::HypotheticEnvironment::HypotheticEnvironment(HypotheticBattle * owner_, const Environment * upperEnvironment)
	: owner(owner_),
	env(upperEnvironment)
{

}

const Services * HypotheticBattle::HypotheticEnvironment::services() const
{
	return env->services();
}

const Environment::BattleCb * HypotheticBattle::HypotheticEnvironment::battle(const BattleID & battleID) const
{
	assert(battleID == owner->getBattleID());
	return owner;
}

const Environment::GameCb * HypotheticBattle::HypotheticEnvironment::game() const
{
	return env->game();
}

} // namespace BattleModel
