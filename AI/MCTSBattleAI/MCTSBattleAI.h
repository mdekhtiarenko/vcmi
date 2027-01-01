/*
 * MCTSBattleAI.h, part of VCMI engine (coursework experiment, not for upstream)
 *
 * A deliberately simple Monte Carlo Tree Search battle AI used to validate the
 * experimental setup: UCT over HypotheticBattle, every action of the active unit in the tree (or the old reduced
 * set: one attack or one move per enemy, plus defend and wait), greedy rollouts over the reduced set and an
 * army-value evaluation.
 *
 * Every attack in the model rolls its damage, luck and death blow the way the server does, from a
 * seeded generator, and units roll good morale (an extra turn) and bad morale (a lost turn) with the
 * chances of the game settings.
 *
 * Settings come from environment variables:
 *   VCMI_MCTS_ITERS   iterations per decision (default 100)
 *   VCMI_MCTS_ROLLOUT_ROUNDS  rollout length in battle rounds: a rollout plays the rest of the round it starts in
 *                     and then this many full rounds (default 3)
 *   VCMI_MCTS_SEED    rollout RNG seed (default 1)
 *   VCMI_MCTS_MAX_MS  safety time cap per decision in ms (default 2000)
 *   VCMI_MCTS_STATS   file to append one line per decision to (default: none)
 *   VCMI_MCTS_SPELLS  1 (default): the search also tries spells of our own hero, as one more action of the
 *                     unit whose turn it is (the hero casts in our units' turns, once a round, and the unit
 *                     still acts after it, as on the server); 0: units only
 *   VCMI_MCTS_ENEMY_SPELLS  1 (default): the search also lets the enemy hero cast, in the enemy's turns, the spells
 *                     it has cast in this battle so far, guessed from what a player sees (MCTSEnemyHero); 0: off
 *   VCMI_MCTS_ROLLOUT  "greedy" (default): in a rollout every unit takes its most valuable attack, or moves towards
 *                     the nearest enemy it can't attack, or defends; "random": a random action of the reduced set
 *   VCMI_MCTS_ROLLOUT_EPS  with greedy rollouts, the share of unit turns that take a random action instead (default 0.1)
 *   VCMI_MCTS_C  the UCB1 exploration constant: how much a rarely tried action gains over a well tried one (default 0.1)
 *   VCMI_MCTS_ROLLOUT_SPELLS  in a rollout, a hero that may cast in its unit's turn casts a spell first: "plan"
 *                     (default): the first spell that can be cast of its side's ranking by the quick estimate, made once
 *                     per decision (ours from its book, the enemy's from what it has cast), on the same target or, when
 *                     that is dead, the most valuable unit of the same side; "eval": the quick estimate again in every
 *                     state (slow); "0": no spells in rollouts
 *   VCMI_MCTS_ACTIONS  the actions the tree tries in a state: "all" (default): every legal action of the active unit
 *                     (a move to every hex it can reach, a melee attack on every enemy from every hex it can attack
 *                     from, a shot at every enemy it can shoot, its own spells on every legal target, defend, wait)
 *                     and every spell its hero can cast on every legal target; "units": the same for the unit, with
 *                     only the VCMI_MCTS_SPELL_CANDIDATES best hero spells; "reduced": the old reduced set (one attack
 *                     or one move per enemy, defend, wait, the best hero spells). Rollouts use the reduced set always.
 *   VCMI_MCTS_SPELL_CANDIDATES  how many of our hero's spells, each on its best target, the search tries in a
 *                     state with VCMI_MCTS_ACTIONS "units" or "reduced", and the rollout's spell plan ranks (default 4)
 *   VCMI_MCTS_REUSE   1 (default): the tree is kept between decisions of a battle; the next decision follows the actions
 *                     seen in the battle since (ours and the enemy's) from the old root and goes on from the node they lead
 *                     to, with its statistics; when an action seen is not an edge of the tree, the tree starts empty; 0: a
 *                     new tree for every decision
 *   VCMI_MCTS_PREDICT_SAMPLES  how many model outcomes of the chosen action to sample for the
 *                     model-vs-server comparison of the duel harness (default 0: none)
 *   VCMI_MCTS_SELECT  how a node picks the child a descent takes: "expandall" (default): the first legal action
 *                     without a child, in list order, and UCB1 over the legal children once every legal action has one;
 *                     "pw": progressive widening, a node visited n times may have k(n) = max(1, ceil(C * (n + 1)^ALPHA))
 *                     children of the actions legal in the descent's state besides the always-keep ones (defend, wait,
 *                     the unit's own spells, heals and catapult shots, NO_CAST), which take no place in k; the next is the first
 *                     legal action without a child in widenOrder, else UCB1 with per-action availability over the
 *                     legal children; the VCMI_MCTS_PW_* variables are read and checked only with "pw"
 *   VCMI_MCTS_PW_C    "pw": C of k(n), above 0 (default 1)
 *   VCMI_MCTS_PW_ALPHA  "pw": ALPHA of k(n), from 0 to 1 (default 0.5; 0: a fixed k = ceil(C))
 *   VCMI_MCTS_PW_KEEP  "pw": where the always-keep actions of rankActions are open besides the k(n) others: "1"
 *                     (default) at every node, "root" at the root only, "0" nowhere; where not, they count in k(n)
 *   VCMI_MCTS_HERO_LEVEL  "0" (default): a unit's actions and its hero's casts are one list; "1": when our hero can
 *                     cast in our unit's turn, the node lists NO_CAST and the casts, and the node after either lists
 *                     the unit's actions without casts. Needs VCMI_MCTS_SELECT "pw" (else the settings throw). The
 *                     enemy's casts stay in its units' lists, as with "0". The decision sends the most visited cast when
 *                     it beats NO_CAST by VCMI_MCTS_HERO_MARGIN, else the most visited action of the unit under NO_CAST.
 *                     NO_CAST is in the always-keep set (kept where VCMI_MCTS_PW_KEEP keeps that set, counted in k(n)
 *                     elsewhere) and first in widenOrder; with VCMI_MCTS_PW_KEEP "root", the node under the root's
 *                     NO_CAST counts as the root. The stats' maxdepth counts the hero's nodes too, so with "1" it is
 *                     not comparable with logs of "0"
 *   VCMI_MCTS_PW_HERO_C  with VCMI_MCTS_HERO_LEVEL "1": C of k(n) at a node that lists NO_CAST, above 0 (default 0.5:
 *                     k(200) = 8 casts besides NO_CAST)
 *   VCMI_MCTS_HERO_MARGIN  with VCMI_MCTS_HERO_LEVEL "1": the most visited cast is sent only when it is clearly better
 *                     than NO_CAST: the mean reward of the unit's most visited action under the cast, minus that of the
 *                     unit's action of the highest mean under NO_CAST (each with 2 visits or more, else the child
 *                     itself), is above this many standard errors of that difference; 0 or above (default 1)
 *   VCMI_MCTS_HERO_MIN_GAIN  with VCMI_MCTS_HERO_LEVEL "1": and that difference is above this much reward, from 0 to
 *                     below 1 (default 0.005: a hundredth of an army's value, as the reward is 0.5 + (own share - enemy
 *                     share) / 2). The reward does not count the mana a cast costs
 *
 * License: GNU General Public License v2.0 or later
 */
#pragma once

#include "../../lib/battle/BattleHex.h"
#include "../../lib/callback/CBattleGameInterface.h"

#include "../../lib/battle/IBattleInfoCallback.h"
#include "../../lib/constants/EntityIdentifiers.h"

#include <optional>
#include <random>

class IGameSettings;
class BattleAction;
class CBattleInfoCallback;
class CSpell;

namespace battle
{
class Unit;
}

/// The search's model of the battle: our own battle model with our fixes of HypotheticBattle (AI/BattleModel).
/// BattleAI keeps the model of clean VCMI, so that it stays a fixed opponent while this model changes
namespace BattleModel
{
class HypotheticBattle;
class DamageCache;
}

/// One action of a unit or its hero, stored as a description so that it can be replayed on a fresh state
struct MCTSAction
{
	/// NO_CAST: the hero of unitId's side does not cast in this turn of the unit (VCMI_MCTS_HERO_LEVEL); a tree edge
	/// only, it changes no state and never goes to the server
	enum class Kind : uint8_t { ATTACK, MOVE, DEFEND, HERO_SPELL, WAIT, HEAL, CATAPULT, CREATURE_SPELL, NO_CAST };

	Kind kind = Kind::DEFEND;
	uint32_t unitId = 0;
	uint32_t targetId = 0; // attack target, or the enemy a move goes towards
	bool shooting = false;
	BattleHex from = BattleHex::INVALID; // melee: hex to attack from; move: destination
	BattleHex defenderPos = BattleHex::INVALID;
	int distance = 0; // movement distance for melee attacks, as PotentialTargets computes it
	// HEAL: the first aid tent's own rule picks the unit (the server's automatic heal), else it heals targetId
	bool automaticTarget = false;

	// HERO_SPELL: the hero of the side of unitId casts the spell; every aim is a unit (by id, wherever it stands
	// then, alive or a corpse) or a hex when there is no unit
	// CREATURE_SPELL: the unit casts its own spell the same way; with randomSpell (a master genie) the spell is
	// NONE and the server picks one of the beneficial spells for the one aim, a unit of the caster's side
	SpellID spell = SpellID::NONE;
	bool randomSpell = false;
	std::vector<std::pair<int32_t, BattleHex>> aims;
	double spellScore = 0; // the quick estimate that picked this cast among the hero's spells (for the stats)
	double rolloutValue = 0; // for the greedy rollout: an attack's value, or minus the distance a move leaves to its enemy

	/// HERO_SPELL of a hero this view does not see (the enemy's): what the AI guesses of that hero for this spell,
	/// kept in the action so that the cast plays the same way every time; unset for our own hero
	struct GuessedHero
	{
		int32_t level = 0; // school level the spell is cast with
		int32_t power = 0; // spell power, as the enemy hero's window shows it
		int32_t duration = 0; // rounds the spell's effects last
		double damageScale = 1.0; // damage against what level and power alone give (sorcery, specialty, artifacts)
	};
	std::optional<GuessedHero> guessedHero;

	std::string toString() const;
};

/// Randomness of the search model: the generator for damage rolls (an attack needs one), and luck, death blow and morale on or off.
struct MCTSChance
{
	std::mt19937_64 * rng = nullptr;

	/// luck, death blow and morale rolls; need rng
	bool luckMorale = false;
	std::vector<int> goodMoraleChance;
	std::vector<int> badMoraleChance;
	std::vector<int> goodLuckChance;
	std::vector<int> badLuckChance;
	int moraleDice = 24;
	int luckDice = 24;
	bool luckyStrikeAffectsAll = false;

	/// Chance tables as the server's GameRandomizer reads them
	void loadTables(const IGameSettings & settings);
	/// One roll of a morale or luck value against a chance table, without the server's per-army bias
	bool rollTable(const std::vector<int> & chances, int dice, int value) const;
	bool rollPercent(int percentageChance) const;
};

/// What the AI knows of the enemy hero's spells, from what a player sees in VCMI's battle interface: the hero's
/// window (primary skills, mana), the spells the hero cast in this battle, how many units each cast touched, the
/// rounds its effects last and the damage it did. The spellbook, secondary skills and artifacts stay hidden, so
/// the enemy is assumed to cast only the spells it has already cast, and the rest is guessed from the hero's level.
struct MCTSEnemyHero
{
	struct KnownSpell
	{
		SpellID id;
		int32_t minLevel = 0; // levels a cast left possible: the units it touched (mass or not) and the mana it took
		int32_t maxLevel = 3;
		int32_t duration = 0; // rounds its effects last, as seen; 0: not seen, the hero's spell power
		double damageScale = 1.0; // damage done against the damage of the guessed level and the visible power
	};

	BattleSide side = BattleSide::NONE; // NONE: no enemy hero, or the search does not use its spells
	int32_t power = 0;
	int32_t typicalLevel = 0; // school level guessed from the hero's level, for a spell nothing else shows
	int32_t mana = -1; // the hero's mana as its window last showed it, -1 before the first look
	std::vector<KnownSpell> spells;

	KnownSpell & spell(SpellID id);
	MCTSAction::GuessedHero guessFor(const KnownSpell & known) const;
	/// school level a hero of `heroLevel` typically has: 0 below level 5, 1 below 10, 2 below 15, then 3
	static int32_t typicalSchoolLevel(int32_t heroLevel);
	/// lowest school level at which a hero's cast of the spell is mass (affects every unit of a side), -1 if none
	static int32_t massLevel(const SpellID & id);
};

/// Where CMCTSBattleAI::rankActions puts an action in its rank order; a lower tier comes first
enum class MCTSTier : uint8_t
{
	BEST, ///< the best attack on each enemy that can act, when its attack value is positive; the hero casts the quick estimate scores above 0; NO_CAST
	BASE, ///< the always-keep set; the best attack on each disabled enemy or for no value; one cast of every hero spell; one move towards each enemy the unit can't attack
	ATTACK, ///< every other attack
	SPELL, ///< every other hero cast
	MOVE ///< every other move
};

/// How CMCTSBattleAI::rankActions ranks one action of a list
struct MCTSActionRank
{
	MCTSTier tier = MCTSTier::MOVE;
	/// share of the search the quick estimates give the action; the priors of a list sum to 1, an always-keep action
	/// has at least 0.03 / (their number), an attack on a blind, paralysed or petrified unit less than one on an active unit
	double prior = 0;
	/// in the set no pruning may drop: defend, wait and the unit's own actions (its spells, heals, catapult shots), and
	/// NO_CAST. Attacks and hero casts are not in it: progressive widening opens them through k(n), best attacks first
	bool alwaysKeep = false;
	int rank = 0; ///< position in the order by tier, then prior (higher first), then position in the list; 0 is first
};

/// Predicted state of every unit after an action, used to compare the search model with the server
struct MCTSPrediction
{
	bool valid = false;
	std::map<uint32_t, std::pair<int, int64_t>> units; // id -> (count, total health)
	int32_t nextActiveUnit = -1;
};

class CMCTSBattleAI : public CBattleGameInterface
{
public:
	using HypotheticBattle = BattleModel::HypotheticBattle;
	using DamageCache = BattleModel::DamageCache;

	struct Settings
	{
		int iterations = 100;
		int rolloutRounds = 3;
		uint32_t seed = 1;
		int maxMs = 2000;
		std::string statsFile;
		std::string label; // free text written to every stats line (e.g. the duel seed)
		int predictSamples = 0;
		bool heroSpells = true;
		bool enemyHeroSpells = true;
		int spellCandidates = 4;
		bool greedyRollouts = true;
		double rolloutEpsilon = 0.1;
		double exploration = 0.1; // UCB1 constant C; rewards are 0..1; 0.1 won most duels vs BattleAI
		enum class RolloutSpells : uint8_t { OFF, PLAN, EVAL } rolloutSpells = RolloutSpells::PLAN;
		bool reuseTree = true;
		enum class ActionSet : uint8_t { REDUCED, UNITS, ALL } actionSet = ActionSet::ALL;
		/// How a node picks the child a descent takes (VCMI_MCTS_SELECT)
		enum class Selection : uint8_t
		{
			EXPAND_ALL, ///< the first legal action without a child, in list order; UCB1 once every legal action has one
			PROGRESSIVE_WIDENING ///< k(n) children in widenOrder, then UCB1 with per-action availability
		} selection = Selection::EXPAND_ALL;
		double widenC = 1; ///< PROGRESSIVE_WIDENING: k(n) = max(1, ceil(widenC * (n + 1)^widenAlpha))
		double widenAlpha = 0.5;
		/// PROGRESSIVE_WIDENING: where the always-keep actions of rankActions are allowed besides the k(n) others
		enum class WidenKeep : uint8_t
		{
			NONE, ///< nowhere: they count in k(n)
			ROOT, ///< at the root; below it they count in k(n)
			EVERY_NODE ///< at every node: each gets its child before UCB1 starts at the node
		} widenKeep = WidenKeep::EVERY_NODE;
		/// VCMI_MCTS_HERO_LEVEL: whether our hero decides to cast or not (NO_CAST) in a node of its own before the unit acts
		bool heroLevel = false;
		/// VCMI_MCTS_PW_HERO_C: C of k(n) at a node that lists NO_CAST, in place of widenC
		double heroWidenC = 0.5;
		/// VCMI_MCTS_HERO_MARGIN: the decision sends the hero's most visited cast only when the mean reward of the line under
		/// it is above that of the best line under NO_CAST by more than this many standard errors of the difference
		double heroMargin = 1;
		/// VCMI_MCTS_HERO_MIN_GAIN: and only when that difference is above this much reward
		double heroMinGain = 0.005;

		static Settings fromEnvironment();
	};

	struct DecisionStats
	{
		int actions = 0;
		int iterations = 0;
		double ms = 0;
		int nodes = 0;
		int maxDepth = 0;
		int descentSteps = 0; // nodes the descents passed through
		int skippedSteps = 0; // of them, nodes where a stored action could not be made in the replayed state
		bool timedOut = false;
		std::string chosen;
		int chosenVisits = 0;
		double chosenMean = 0;
		int reusedVisits = 0; ///< visits of the subtree kept from the previous decision; 0 when the tree started empty
		/// visits of the kept node the actions seen since the previous decision lead to, of which reusedVisits are those of
		/// its children that this decision's root has; 0 when they lead to no kept node where this unit acts
		int reusedNodeVisits = 0;
		int expanded = 0; // nodes whose actions were listed
		int64_t expandedActions = 0; // actions of those nodes together (mean branching = expandedActions / expanded)
		int heroSpellActions = 0; // hero casts among the root's actions
		double chosenTotal2 = 0; ///< sum of the squared rewards of the chosen root child, for its standard deviation
		double rootMean = 0; ///< mean reward of the root's visits (with tree reuse, the kept ones too)
		/// only with a stats file: the chosen root action's position in widenOrder under PROGRESSIVE_WIDENING, else the
		/// rank rankActions gives it
		int chosenRank = 0;
		int attackActions = 0; ///< attacks, shots and catapult shots among the root's actions
		int moveActions = 0; ///< moves among the root's actions
		int unitSpellActions = 0; ///< the unit's own spells and first aid heals among the root's actions
		int passiveActions = 0; ///< defend and wait among the root's actions
		int widenK = 0; ///< PROGRESSIVE_WIDENING: k(n) of the root for its visit count at the end
		int widenTried = 0; ///< PROGRESSIVE_WIDENING: root actions with a child at the end
		int widenKept = 0; ///< PROGRESSIVE_WIDENING: always-keep actions of the root
		int ties = 0; ///< actions with the visit count of the chosen one at its node, the chosen included
		/// visits of every root action, in the order of the root's actions; 0: untried. Filled under every selection
		std::vector<int> rootVisits;
		/// the most visited child's action at each node from the root down, while the node has a child (the first of
		/// equals in the node's order); with tree reuse, the line along which the next decision keeps the most visits
		std::vector<MCTSAction> principalLine;
		std::vector<int> principalVisits; ///< visits of the node each action of principalLine leads to
		bool heroNode = false; ///< VCMI_MCTS_HERO_LEVEL: the root lists NO_CAST and the hero's casts
		int unitActions = 0; ///< actions of the unit at the decision: the root's, or with heroNode those under NO_CAST
		/// with heroNode: NO_CAST was the most visited, or the most visited cast was not clearly better than it (heroMargin,
		/// heroMinGain), and the chosen is the unit's action under NO_CAST
		bool chosenUnderNoCast = false;
		/// with heroNode: the most visited root action was a cast that was not clearly better than NO_CAST; the
		/// principal line then still starts with that cast, though the unit's action under NO_CAST is sent
		bool castBelowMargin = false;
		/// visits of the actions of the list the sent action is in: the root's, or with chosenUnderNoCast the unit's
		/// actions under the root's NO_CAST, in the order of that list (0: no child)
		std::vector<int> chosenLevelVisits;
	};

	CMCTSBattleAI();
	explicit CMCTSBattleAI(const Settings & settings);
	~CMCTSBattleAI() override;

	void initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB) override;
	void initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB, AutocombatPreferences autocombatPreferences) override;

	void activeStack(const BattleID & battleID, const CStack * stack) override;
	void yourTacticPhase(const BattleID & battleID, int distance) override;
	void battleStart(const BattleID & battleID, const CCreatureSet * army1, const CCreatureSet * army2, int3 tile, const CGHeroInstance * hero1, const CGHeroInstance * hero2, BattleSide side, bool replayAllowed) override;
	/// what a player sees of the enemy hero's casts: the spell and the units it touched, the effects and their rounds,
	/// the damage
	void battleSpellCast(const BattleID & battleID, const BattleSpellCast * sc) override;
	void battleStacksEffectsSet(const BattleID & battleID, const SetStackEffect & sse) override;
	void battleStacksAttacked(const BattleID & battleID, const std::vector<BattleStackAttacked> & bsa, bool ranged) override;
	/// every action a player sees, ours and the enemy's, for the next decision to follow in the kept tree
	void actionFinished(const BattleID & battleID, const BattleAction & action) override;

	/// What the AI knows of the enemy hero, kept up to date at every decision and by the events above
	MCTSEnemyHero enemyHero;

	/// Statistics of every decision made so far
	std::vector<DecisionStats> decisions;
	/// Prediction for the last action this AI sent, filled in every decision
	MCTSPrediction lastPrediction;
	/// State before the last action and model outcomes of it, sampled when predictSamples > 0
	MCTSPrediction lastBefore;
	std::vector<MCTSPrediction> lastSamples;

	// The pieces below are public so that the duel harness and tests can use the same model

	/// The reduced action set for the active unit of hb, in a fixed order: attacks, moves, defend
	static std::vector<MCTSAction> generateActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, DamageCache & cache);
	/// Spells our hero (the hero of a side this view knows) can cast now, in the turn of a unit of that side: for every
	/// spell the best target by a quick estimate (the army value the cast takes or gives at once, plus a share of the
	/// value of the units it puts an effect on), the `limit` best spells, best first. Empty when the hero can't cast.
	/// With `enemyHero`, a unit of the enemy's side gets the known spells of the enemy hero the same way, cast by a guess
	/// of that hero (MCTSAction::guessedHero).
	static std::vector<MCTSAction> generateSpellActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, DamageCache & cache, int limit, const MCTSEnemyHero * enemyHero = nullptr);
	/// Every legal action of the active unit of hb, in the order the tree tries them: attacks and shots by value, the
	/// unit's own spells, defend, wait, moves (nearest to an enemy first). A berserk unit gets the reduced set (its
	/// action is forced). With `rng`, a unit that rolls its spell for the turn (a faerie dragon) rolls it with it,
	/// without one it gets no spell.
	static std::vector<MCTSAction> generateAllActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, DamageCache & cache, std::mt19937_64 * rng);
	/// The unit's own spells (SPELLCASTER and RANDOM_SPELLCASTER abilities) on every legal target
	static std::vector<MCTSAction> generateCreatureSpellActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, std::mt19937_64 * rng);
	/// Every spell the hero of the unit's side can cast now, on every legal target (both destinations of two-target
	/// spells), with the same knowledge of the enemy hero as generateSpellActions; casts on hexes that touch the same
	/// units count once, except for spells that place an obstacle
	static std::vector<MCTSAction> generateAllHeroSpellActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, const MCTSEnemyHero * enemyHero = nullptr);
	/// Tier, prior and always-keep flag of every action of `legal`, the actions of one unit whose turn it is in `state`.
	/// The prior is a softmax of the quick estimates within groups of actions of one kind, each group with a fixed share
	static std::vector<MCTSActionRank> rankActions(const HypotheticBattle & state, const std::vector<MCTSAction> & legal, const DamageCache & cache);
	/// Positions in `ranks` in the order progressive widening adds children: the BEST and BASE tiers by rank (the best
	/// attacks and NO_CAST first, then the other BEST and BASE actions, defend and wait among them), then the ATTACK,
	/// SPELL and MOVE tiers in turns, each by rank
	static std::vector<size_t> widenOrder(const std::vector<MCTSActionRank> & ranks);
	/// Progressive widening at a node visited `visits` times, with `children` its child per action (-1: none), legalIndex
	/// its actions legal in the descent's state and `ranks` their ranks: the position in legalIndex of the action to add a
	/// child for, -1 when UCB1 picks among the children; `atRoot` matters under WidenKeep::ROOT (with the hero level, the
	/// root's NO_CAST child counts as the root), and `heroNode` when the node lists NO_CAST, whose k(n) has its own C
	static int widenStep(const std::vector<int> & children, const std::vector<int> & legalIndex, const std::vector<MCTSActionRank> & ranks, int visits, bool atRoot, const Settings & settings, bool heroNode = false);
	/// The spells a master genie may cast at `subject`, in the order of scripts/battleAction/randomSpell.lua
	static std::vector<const CSpell *> genieSpells(const CBattleInfoCallback & battle, const battle::Unit * caster, const battle::Unit * subject);
	/// Applies an action of the active unit and passes the turn to the next unit (starting a new round if needed).
	/// With a generator in chance, attacks roll their damage like the server; without one, damage is the average.
	static void applyAction(std::shared_ptr<HypotheticBattle> hb, const MCTSAction & action, DamageCache & cache, const MCTSChance & chance = {});
	/// Damage the server deals for a damage range and a number of attackers: the mean of min(10, count) uniform rolls
	static int64_t rollDamage(const DamageRange & range, int32_t attackerCount, std::mt19937_64 & rng);
	/// Seed of the generator for one iteration of one decision, so that every rollout can be replayed
	static uint64_t iterationSeed(uint32_t seed, uint64_t decision, uint64_t iteration);
	/// Value of a search state for `ourSide`, from 0 to 1: 0.5 + 0.5 * (ownShare - enemyShare), where a share is the army
	/// value left against the army value at the start of the decision. The same formula for a battle that is over and one
	/// that isn't: a win counts the enemy share as 0, a loss counts our share as 0, so a costly win scores below a
	/// cheap unfinished fight. A draw (`winner` is NONE) scores 0, like a total loss.
	static double stateValue(std::optional<BattleSide> winner, BattleSide ourSide, double ownShare, double enemyShare);
	/// Sum over alive units of a side: value of one creature * health left / health of one creature
	static double armyValue(const CBattleInfoCallback & battle, BattleSide side, const DamageCache & cache);
	static MCTSPrediction snapshot(const CBattleInfoCallback & battle);
	/// for tests: the actions the search considers for the active unit, and the model's outcome of one of them drawn
	/// `samples` times with chance seeds seed, seed+1, ...
	std::vector<MCTSAction> currentActions(const BattleID & battleID, const CStack * stack) const;
	/// for tests: the actions the tree tries for the active unit with these settings; with `heroDecided`, those after
	/// NO_CAST or a hero cast in the unit's turn (VCMI_MCTS_HERO_LEVEL)
	std::vector<MCTSAction> treeActions(const BattleID & battleID, const CStack * stack, bool heroDecided = false) const;
	/// for tests: the same for `unit` in a state of the model, such as one after a good morale roll
	std::vector<MCTSAction> treeActionsIn(std::shared_ptr<HypotheticBattle> state, const battle::Unit * unit, bool heroDecided = false) const;
	std::vector<MCTSPrediction> sampleOutcomes(const BattleID & battleID, const MCTSAction & action, int samples, uint64_t seed) const;
	/// damage range of one strike as the search model computes it, from the current battle (for tests)
	DamageEstimation modelDamageRange(const BattleID & battleID, uint32_t attackerId, uint32_t defenderId, bool ranged) const;
	/// Test helpers: the search model built on the current battle state, and the end of a turn in it
	std::shared_ptr<HypotheticBattle> modelBattle(const BattleID & battleID) const;
	static void modelFinishTurn(std::shared_ptr<HypotheticBattle> hb, BattleSide sideThatMoved);
	/// The units a multi-hex attack also strikes, as CBattleInfoCallback::getAttackedCreatures picks them for the server,
	/// in the same order (by hex, enemies first), which decides the order of their damage rolls and reactions
	static battle::Units attackedUnits(const CBattleInfoCallback & battle, const battle::Unit * attacker, BattleHex targetHex, bool ranged);
	/// Test helper: a HERO_SPELL action cast in full on the model, without the turn that follows; false when it can't be cast
	static bool modelHeroSpell(std::shared_ptr<HypotheticBattle> hb, const MCTSAction & action);
	BattleAction toBattleAction(const BattleID & battleID, const CStack * stack, const MCTSAction & action) const;

private:
	Settings settings;
	BattleSide side = BattleSide::NONE;
	std::shared_ptr<CBattleCallback> cb;
	std::shared_ptr<Environment> env;
	std::mt19937 rng;
	uint64_t decisionCounter = 0;

	/// enemy hero cast seen last, until our next decision: its effects and damage come in the next events
	/// The enemy hero's last cast, until the damage and the effects it did have been seen
	struct EnemyCast
	{
		SpellID spell;
		int32_t level = 0; // the level guessed at the cast
		std::vector<uint32_t> affected; // the units the cast touched
		bool damageSeen = false;
	};
	std::optional<EnemyCast> pendingEnemyCast;

	/// The tree of the last decision and the actions seen since (VCMI_MCTS_REUSE)
	struct SearchTree;
	std::unique_ptr<SearchTree> searchTree;

	void refreshEnemyHero(const BattleID & battleID);
	/// the actions the tree lists for the unit whose turn it is in `state`, as settings.actionSet says; with
	/// settings.heroLevel, NO_CAST and the hero's casts while the hero can cast and `heroDecided` is false, else the
	/// unit's actions alone
	std::vector<MCTSAction> treeActionsOf(std::shared_ptr<HypotheticBattle> state, const battle::Unit * unit, DamageCache & cache, std::mt19937_64 * spellRoll, bool heroDecided = false) const;
	MCTSAction search(const BattleID & battleID, const CStack * stack, DecisionStats & stats);
	void writeStats(const BattleID & battleID, const CStack * stack, const DecisionStats & stats) const;
};
