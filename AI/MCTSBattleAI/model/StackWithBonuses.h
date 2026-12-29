/*
 * StackWithBonuses.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include <vstd/RNG.h>

#include <vcmi/Environment.h>
#include <vcmi/ServerCallback.h>

#include "../../../lib/bonuses/Bonus.h"
#include "../../../lib/battle/BattleProxy.h"
#include "../../../lib/battle/CUnitState.h"
#include "../../../lib/battle/BattleAction.h"
#include "../../../lib/battleScripts/BattleEventPayload.h"

class IBattleEventScript;
class CStack;
struct SpellCreatedObstacle;

namespace spells
{
class BattleCast;
class Caster;
class Spell;
}

namespace MCTSModel
{
class HypotheticBattle;

///Fake random generator, used by AI to evaluate random server behavior
class RNGStub final : public vstd::RNG
{
public:
	int nextInt() override
	{
		return 0;
	}

	int nextBinomialInt(int coinsCount, double coinChance) override
	{
		return coinsCount * coinChance;
	}

	int nextInt(int lower, int upper) override
	{
		return (lower + upper) / 2;
	}
	int64_t nextInt64(int64_t lower, int64_t upper) override
	{
		return (lower + upper) / 2;
	}
	double nextDouble(double lower, double upper) override
	{
		return (lower + upper) / 2;
	}

	int nextInt(int upper) override
	{
		return upper / 2;
	}
	int64_t nextInt64(int64_t upper) override
	{
		return upper / 2;
	}
	double nextDouble(double upper) override
	{
		return upper / 2;
	}
};

class StackWithBonuses : public battle::CUnitState, public virtual IBonusBearer
{
public:
	std::vector<Bonus> bonusesToAdd;
	std::vector<Bonus> bonusesToUpdate;
	std::set<std::shared_ptr<Bonus>> bonusesToRemove;
	int treeVersionLocal;

	StackWithBonuses(const HypotheticBattle * Owner, const battle::CUnitState * Stack);

	StackWithBonuses(const HypotheticBattle * Owner, const battle::Unit * Stack);

	StackWithBonuses(const HypotheticBattle * Owner, const battle::UnitInfo & info);

	virtual ~StackWithBonuses();

	StackWithBonuses & operator= (const battle::CUnitState & other);

	///IUnitInfo
	const CCreature * unitType() const override;

	int32_t unitBaseAmount() const override;

	uint32_t unitId() const override;
	BattleSide unitSide() const override;
	PlayerColor unitOwner() const override;
	SlotID unitSlot() const override;

	///IBonusBearer
	TConstBonusListPtr getAllBonuses(const CSelector & selector, const std::string & cachingStr = "") const override;
	/// CBonusSystemNode::limitBonuses: of one spell's effects only those of the highest mastery count
	void keepHighestMastery(BonusList & ret, const CSelector & selector) const;

	int32_t getTreeVersion() const override;

	void addUnitBonus(const std::vector<Bonus> & bonus);
	void updateUnitBonus(const std::vector<Bonus> & bonus);
	void removeUnitBonus(const std::vector<Bonus> & bonus);

	void removeUnitBonus(const CSelector & selector);

	/// as CBonusSystemNode::reduceBonusDurations(Bonus::NTurns) does to a real stack at a new round
	void reduceDurations();

	void spendMana(ServerCallback * server, const int spellCost) const override;
	std::string getDescription() const override;

	/// as CStack::magicResistance: with the resistance aura of an adjacent unit of the same player (unicorns)
	int32_t magicResistance() const override;

private:
	const IBonusBearer * origBearer;
	/// a unit added during the battle (summoned, cloned) gets its bonuses as the server's CStack::localInit
	/// gives them: from its side's army (hero, artifacts, battlefield) and from its creature type
	std::shared_ptr<CStack> addedUnitBearer;
	const HypotheticBattle * owner;

	const CCreature * type;
	ui32 baseAmount;
	uint32_t id;
	BattleSide side;
	PlayerColor player;
	SlotID slot;
};

class HypotheticBattle final : public BattleProxy, public battle::IUnitEnvironment
{
public:
	std::map<uint32_t, std::shared_ptr<StackWithBonuses>> stackStates;

	/// hero casts made in the model: mana spent, casts this round (on top of the real battle's unless a round passed), spells used
	std::map<BattleSide, int32_t> heroManaSpent;
	std::map<BattleSide, int32_t> castSpellsInModel;
	std::map<BattleSide, std::vector<SpellID>> usedSpellsInModel;
	bool castCountersReset = false;
	/// rounds that began in the model, on top of the real battle's round
	int32_t roundsInModel = 0;

	void recordPack(CPackForClient & pack);
	/// mana a hero this view does not see pays for a cast in the model (a hero it sees pays with SetMana)
	void spendHiddenHeroMana(BattleSide side, int32_t amount) { heroManaSpent[side] += amount; }

	/// Evaluates a cast in the model. The engine's castEval plays only the spell's effects; for a hero's spell the
	/// model also pays the mana, counts the cast for the round and gives the opponent the mana its familiars
	/// channel, as a real cast does, so that an evaluation that goes on after it does not let the hero cast again
	/// for free. Units' and obstacles' spells are evaluated as the engine does it.
	void evaluateCast(spells::BattleCast & cast, const battle::Target & target);
	/// Mana a hero spell costs a guess of a hero this view does not see: the spell's cost at the school level the
	/// guess casts with, changed by the units that make spells cheaper for their side or dearer for the enemy
	int32_t hiddenHeroSpellCost(const spells::Spell * spell, const spells::Caster * caster) const;

	const Environment * env;

	HypotheticBattle(const Environment * ENV, Subject realBattle);

	bool unitHasAmmoCart(const battle::Unit * unit) const override;
	PlayerColor unitEffectiveOwner(const battle::Unit * unit) const override;

	std::shared_ptr<StackWithBonuses> getForUpdate(uint32_t id);

	BattleID getBattleID() const override;

	int32_t getActiveStackID() const override;

	battle::Units getUnitsIf(const battle::UnitFilter & predicate) const override;

	void nextRound() override;
	void nextTurn(uint32_t unitId, BattleUnitTurnReason reason) override;

	void addUnit(uint32_t id, const JsonNode & data) override;
	void updateUnit(uint32_t id, const JsonNode & data, int64_t healthDelta) override;
	void moveUnit(uint32_t id, const BattleHex & destination) override;
	void removeUnit(uint32_t id) override;

	/// BattleInfo::updateUnit: a unit that died or came back loses its spell effects, and a killed original takes its
	/// clone along. Call after a unit's health changed outside updateUnit (a hit in the model)
	void unitStateChanged(uint32_t id, bool wasAlive);
	/// BattleFlowProcessor::removeGhosts: summoned, cloned and disintegrated units that died leave the battle
	void removeGhosts();

	void addUnitBonus(uint32_t id, const std::vector<Bonus> & bonus) override;
	void updateUnitBonus(uint32_t id, const std::vector<Bonus> & bonus) override;
	void removeUnitBonus(uint32_t id, const std::vector<Bonus> & bonus) override;

	EWallState getWallState(EWallPart partOfWall) const override;
	void setWallState(EWallPart partOfWall, EWallState state) override;

	/// The gate as the model left it, else as the live battle shows it
	EGateState getGateState() const override;
	void setGateState(EGateState state);
	/// BattleProcessor::updateGateState after an action: the gate stays open while a unit stands in it, closes behind
	/// the last one, a unit or a force field on the bridge blocks it, and it is destroyed with its wall part
	void updateGateState();

	/// Obstacles the model knows about: what the live battle shows to our side, changed by the model.
	/// Hidden obstacles of the other side are not in the live view, so they are not in the model either.
	ObstacleCList getAllObstacles() const override;
	void addObstacle(const ObstacleChanges & changes) override;
	void updateObstacle(const ObstacleChanges& changes) override;
	void removeObstacle(uint32_t id) override;

	uint32_t nextUnitId() const override;

	int64_t getActualDamage(const DamageRange & damage, int32_t attackerCount, vstd::RNG & rng) const override;
	std::vector<SpellID> getUsedSpells(BattleSide side) const override;
	int32_t getCastSpells(BattleSide side) const override;
	int32_t getHeroMana(BattleSide side) const override;
	/// nullptr for a side this view does not know: the army object of a hero's side is the hero, whose
	/// spellbook, artifacts and secondary skills a player does not see
	const CArmedInstance * getSideArmy(BattleSide side) const override;
	/// nullptr for a side this view does not know
	const CGHeroInstance * getSideHero(BattleSide side) const override;
	/// what a player sees of a hero, read from the real battle, also for a side whose hero object is hidden
	bool battleHasHero(BattleSide side) const override;
	InfoAboutHero battleGetHeroInfo(BattleSide side) const override;
	int32_t getRound() const override;
	int32_t getEnchanterCounter(BattleSide side) const override;
	int3 getLocation() const override;
	BattleLayout getLayout() const override;

	int32_t getTreeVersion() const;

	void makeWait(const battle::Unit * activeStack);

	/// War machines as the server plays them (AutomaticActions::chooseWarMachineAction): the action the CPU makes for
	/// the unit, or nothing when the unit is no such machine or its player controls it this turn. Whether the hero of
	/// the unit's side controls the machine is known for the side this view plays; the other side's secondary skills
	/// are hidden from a player, so its machines are taken to act on their own. `rng` rolls a control chance below 100
	std::optional<BattleAction> automaticWarMachineAction(const battle::Unit & unit, vstd::RNG * rng) const;
	/// True when the hero of the unit's side controls the war machine this turn, as far as this view knows
	bool knowsManualControl(const battle::Unit & unit, CreatureID machine, vstd::RNG * rng) const;
	/// First aid as heal.lua applies it: the spell of the unit's HEALER ability on `healedId`, or without a target
	/// on the unit of its side that lost the most health. Uses the generator of setRandomGenerator for the amount.
	/// Returns false if nothing was healed
	bool applyFirstAid(uint32_t healerId, std::optional<uint32_t> healedId);
	/// heal.lua canHeal: the healer's first aid would heal this unit (its side, not immune)
	bool canFirstAid(const battle::Unit & healer, const battle::Unit & healed) const;
	/// A catapult shot as catapult.lua applies it: the spell of the unit's CATAPULT ability, the wall section picked
	/// by the spell, with the extra shots of CATAPULT_EXTRA_SHOTS. Returns false if there is no wall to shoot
	bool applyCatapultShot(uint32_t catapultId);

	/// A reaction of a unit to a battle event, as BattleActionProcessor collects it: a predefined reaction of an
	/// ON_COMBAT_EVENT bonus (no script) or the battle event script of a BATTLE_EVENT_TRIGGER bonus
	struct EventTrigger
	{
		BattleEventType event;
		uint32_t self;
		std::optional<uint32_t> other;
		int priority;
		std::shared_ptr<const Bonus> bonus;
		const IBattleEventScript * script;
	};
	/// deaths during the current action whose reactions have not run yet
	struct PendingDeath
	{
		uint32_t unit;
		int64_t damage;
		int32_t killed;
		std::vector<EventTrigger> triggers;
	};
	std::vector<PendingDeath> pendingDeaths;
	/// BattleActionProcessor::collectEventTriggers: the reactions of `self` to the event
	void collectEventTriggers(std::vector<EventTrigger> & pending, BattleEventType event, const battle::Unit * self, const battle::Unit * other) const;
	/// BattleActionProcessor::runEventTriggers: runs the reactions in the order of their priority, with the same
	/// scripts as the server and the generator of setRandomGenerator for their rolls
	void runEventTriggers(std::vector<EventTrigger> & pending, const BattleEventPayload & payload);
	/// BattleActionProcessor::noteDeaths: the death reactions of a unit that dies to the given damage, run when the
	/// action ends (flushPendingDeaths)
	void noteDeath(const battle::Unit * unit, const battle::Unit * killer, int64_t damage, int32_t killed);
	/// BattleActionProcessor::flushPendingEvents at the end of an action: the death reactions noted during it,
	/// such as a phoenix's rebirth
	void flushPendingDeaths();

	/// Walks the unit to the destination as BattleActionProcessor::moveStack does: tile by tile, stopping at
	/// obstacles, which trigger (mines, fire wall) and may end the move (quicksand). A defender opens the gate
	/// when it steps into it, and the gate may close behind it on the way.
	/// Returns false when an obstacle stopped the unit or it died on the way.
	bool moveUnitAlongPath(uint32_t id, const BattleHex & destination);
	/// The obstacles under a unit trigger, as the server does at the end of a defend, wait, shot or attack without moving
	void triggerObstaclesUnder(uint32_t id);
	/// A defend as defend.lua applies it: +20% defence (or +1 when that rounds down to nothing) and the DEFENSIVE_STANCE
	/// bonus until the unit's next turn, the unit marked as defending, then the obstacles under it trigger
	void defendUnit(uint32_t id);

	/// The spells of the attacker's SPELL_AFTER_ATTACK abilities, as BattleActionProcessor::handleAfterAttackCasting
	/// casts them after every attack, a retaliation included, while both units are alive. Rolls each chance with the
	/// generator of setRandomGenerator
	void castAfterAttack(uint32_t attackerId, uint32_t defenderId, bool ranged);

	/// Regeneration as BattleFlowProcessor::getNextStack gives it to the unit next in the turn order: the health
	/// that HP_REGENERATION restores, if the unit has not waited in this round
	void regenerateUnit(uint32_t id);
	/// The effects of BattleFlowProcessor::stackTurnTrigger when the unit gets a turn that the server does not
	/// play by itself: the unit is freed when its binder is gone, poison takes more health (not after a wait),
	/// a mana-draining unit drains the opposing hero once a round. Fear is rolled by the caller
	void startUnitTurn(uint32_t id);
	/// BattleFlowProcessor::removeBrokenBindings after every action: a unit whose binder died or is no longer
	/// adjacent is freed
	void removeBrokenBindings();

	void resetActiveUnit()
	{
		activeUnitId = -1;
	}

	/// Random rolls of spells played on this model (resistance, random placement): a generator makes them like the
	/// server does; without one (the default) they take the middle value, as before
	void setRandomGenerator(vstd::RNG * generator)
	{
		externalRng = generator;
	}

	ServerCallback * getServerCallback();
	const scripting::Pool & getScriptContextPool() const override;

private:
	/// CStack::magicResistance reads the positions and owners of the real battle; while a unit with a resistance
	/// aura is on the battlefield, every unit is kept as a model state, which reads them from the model
	void keepAllUnitsForResistanceAura();

	friend class StackWithBonuses;
	/// The side's army as the bonus parent of a unit added in the model, also for a side whose army getSideArmy hides
	const CArmedInstance * armyForAddedUnit(BattleSide side) const { return subject->getBattle()->getSideArmy(side); }

	std::map<EWallPart, EWallState> wallStates;
	std::optional<EGateState> gateState;

	/// set once the model changes an obstacle; until then the obstacles are read from the live battle
	std::optional<ObstacleCList> localObstacles;
	ObstacleCList & obstaclesForUpdate();
	/// a copy of a spell obstacle that the model may change, put in place of the shared one
	std::shared_ptr<SpellCreatedObstacle> spellObstacleForUpdate(uint32_t id);

	class HypotheticServerCallback : public ServerCallback
	{
	public:
		HypotheticServerCallback(HypotheticBattle * owner_);

		void complain(const std::string & problem) override;
		bool describeChanges() const override;

		vstd::RNG * getRNG() override;
		bool rollCombatAbility(const IBattleInfoCallback & battle, const battle::Unit & actor, int percentageChance) override;

		void apply(CPackForClient & pack) override;

		void apply(BattleLogMessage & pack) override;
		void apply(BattleStackMoved & pack) override;
		void apply(BattleUnitsChanged & pack) override;
		void apply(SetStackEffect & pack) override;
		void apply(StacksInjured & pack) override;
		void apply(BattleObstaclesChanged & pack) override;
		void apply(CatapultAttack & pack) override;
	private:
		HypotheticBattle * owner;
		RNGStub rngStub;
	};

	class HypotheticEnvironment : public Environment
	{
	public:
		HypotheticEnvironment(HypotheticBattle * owner_, const Environment * upperEnvironment);

		const Services * services() const override;
		const BattleCb * battle(const BattleID & battleID) const override;
		const GameCb * game() const override;

	private:
		HypotheticBattle * owner;
		const Environment * env;
	};

	int32_t bonusTreeVersion;
	int32_t activeUnitId;
	vstd::RNG * externalRng = nullptr;
	mutable uint32_t nextId;

	std::unique_ptr<HypotheticServerCallback> serverCallback;
	std::unique_ptr<HypotheticEnvironment> localEnvironment;
};

} // namespace MCTSModel
