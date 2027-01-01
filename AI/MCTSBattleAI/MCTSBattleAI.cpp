/*
 * MCTSBattleAI.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * See MCTSBattleAI.h for what this agent does and how it is configured.
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"
#include "MCTSBattleAI.h"

#include "../BattleModel/AttackPossibility.h"
#include "../BattleModel/PotentialTargets.h"
#include "../BattleModel/StackWithBonuses.h"

#include "../../lib/CStack.h"
#include "../../lib/IGameSettings.h"
#include "../../lib/callback/IGameInfoCallback.h"
#include "../../lib/battle/BattleAction.h"
#include "../../lib/battle/CObstacleInstance.h"
#include "../../lib/bonuses/BonusParameters.h"
#include "../../lib/battle/actions/AutomaticActions.h"
#include "../../lib/battle/actions/BattleActionType.h"
#include "../../lib/battle/CPlayerBattleCallback.h"
#include "../../lib/callback/CBattleCallback.h"
#include "../../lib/GameLibrary.h"
#include "../../lib/mapObjects/CGHeroInstance.h"
#include "../../lib/spells/CSpellHandler.h"
#include "../../lib/spells/ISpellMechanics.h"
#include "../../lib/entities/hero/CHeroClass.h"
#include "../../lib/gameState/InfoAboutArmy.h"
#include "../../lib/networkPacks/PacksForClientBattle.h"
#include "../../lib/networkPacks/SetStackEffect.h"

#include <vstd/RNG.h>

#include <chrono>
#include <fstream>

// the search runs on our own battle model, see AI/BattleModel
using namespace BattleModel;

namespace
{
/// Whether this view of the battle sees the hidden details (spellbook, mana) of a side's hero
bool seesSide(const CBattleInfoCallback & battle, BattleSide side)
{
	const auto mySide = battle.battleGetMySide();
	return mySide == BattleSide::ALL_KNOWING || mySide == side;
}


std::string envOr(const char * name, const std::string & fallback)
{
	const char * value = std::getenv(name);
	return value && *value ? std::string(value) : fallback;
}

/// The number in an environment variable, `fallback` when it is unset or empty; throws when the value is not a number
double envNumber(const char * name, double fallback)
{
	const std::string text = envOr(name, "");
	if(text.empty())
		return fallback;
	size_t used = 0;
	double value = 0;
	try
	{
		value = std::stod(text, &used);
	}
	catch(const std::logic_error &)
	{
		used = 0;
	}
	if(used != text.size())
		throw std::runtime_error(std::string(name) + ": not a number '" + text + "'");
	return value;
}

/// The search's chance generator as the generator a spell asks the server callback for
class ChanceGenerator final : public vstd::RNG
{
public:
	explicit ChanceGenerator(std::mt19937_64 & generator)
		: g(generator)
	{
	}

	int nextInt(int lower, int upper) override { return std::uniform_int_distribution<int>(lower, upper)(g); }
	int64_t nextInt64(int64_t lower, int64_t upper) override { return std::uniform_int_distribution<int64_t>(lower, upper)(g); }
	double nextDouble(double lower, double upper) override { return std::uniform_real_distribution<double>(lower, upper)(g); }
	int nextInt(int upper) override { return nextInt(0, upper); }
	int64_t nextInt64(int64_t upper) override { return nextInt64(0, upper); }
	double nextDouble(double upper) override { return nextDouble(0, upper); }
	int nextInt() override { return nextInt(0, std::numeric_limits<int>::max()); }
	int nextBinomialInt(int coinsCount, double coinChance) override { return std::binomial_distribution<int>(coinsCount, coinChance)(g); }

private:
	std::mt19937_64 & g;
};

/// The hero of a side, when this view of the battle may know its spellbook (our own side, as a player sees it)
const CGHeroInstance * knownHero(const HypotheticBattle & hb, BattleSide heroSide)
{
	if(heroSide == BattleSide::NONE || !seesSide(hb, heroSide))
		return nullptr;
	return hb.battleGetFightingHero(heroSide);
}

/// The destinations of stored aims, on the state the cast is played on: a unit wherever it stands now, or its corpse
/// (resurrection, animate dead, summoning on a corpse); whether the spell can be cast at it is the spell's to say
std::optional<spells::Target> aimsTarget(const CBattleInfoCallback & hb, const std::vector<std::pair<int32_t, BattleHex>> & aims)
{
	spells::Target target;
	for(const auto & [id, hex] : aims)
	{
		if(id >= 0)
		{
			const auto * u = hb.battleGetUnitByID(id);
			if(!u || u->isGhost() || !u->getPosition().isValid())
				return std::nullopt;
			target.emplace_back(u);
		}
		else
			target.emplace_back(hex);
	}
	return target;
}

std::optional<spells::Target> spellTarget(const HypotheticBattle & hb, const MCTSAction & action)
{
	return aimsTarget(hb, action.aims);
}

/// Spell effects a unit carries, to see which units a cast put an effect on
size_t spellEffects(const battle::Unit & u)
{
	return u.getBonuses(Selector::sourceTypeSel(BonusSource::SPELL_EFFECT))->size();
}

/// The enemy hero as the AI guesses it: a caster with the school level, power, duration and damage of
/// MCTSAction::GuessedHero, on the side whose hero this view does not see. It pays its mana in the model it casts
/// in (none when it only evaluates a cast on a view of the battle).
class GuessedHeroCaster final : public spells::Caster
{
public:
	GuessedHeroCaster(PlayerColor owner_, BattleSide side_, HypotheticBattle * battle_, const MCTSAction::GuessedHero & guess_)
		: owner(owner_), side(side_), battle(battle_), guess(guess_)
	{
	}

	int32_t getCasterUnitId() const override { return -1; }
	int32_t getSpellSchoolLevel(const spells::Spell * spell, SpellSchool * outSelectedSchool) const override
	{
		if(outSelectedSchool)
			*outSelectedSchool = SpellSchool::ANY;
		return guess.level;
	}
	int32_t getEffectLevel(const spells::Spell * spell) const override { return guess.level; }
	int64_t getSpellBonus(const spells::Spell * spell, int64_t base, const battle::Unit * affectedStack) const override
	{
		return std::llround(static_cast<double>(base) * guess.damageScale);
	}
	int64_t getSpecificSpellBonus(const spells::Spell * spell, int64_t base) const override { return base; }
	int32_t getEffectPower(const spells::Spell * spell) const override { return guess.power; }
	int32_t getEnchantPower(const spells::Spell * spell) const override { return guess.duration; }
	int64_t getEffectValue(const spells::Spell * spell) const override { return 0; }
	int64_t getEffectRange(const spells::Spell * spell) const override { return 0; }
	PlayerColor getCasterOwner() const override { return owner; }
	std::string getCasterNameTextID() const override { return {}; }
	void getCastDescription(const spells::Spell * spell, const battle::Units & attacked, MetaString & text) const override {}
	void spendMana(ServerCallback * server, const int32_t spellCost) const override
	{
		if(battle)
			battle->spendHiddenHeroMana(side, spellCost);
	}
	int32_t manaLimit() const override { return std::numeric_limits<int32_t>::max(); }
	const CGHeroInstance * getHeroCaster() const override { return nullptr; }
	/// the guess prices its spells itself: lib's battleGetSpellCost needs a hero object, which a player does not see
	std::optional<int32_t> getOwnSpellCost(const spells::Spell * spell) const override
	{
		return battle ? battle->hiddenHeroSpellCost(spell, this) : 0;
	}

private:
	PlayerColor owner;
	BattleSide side;
	HypotheticBattle * battle;
	MCTSAction::GuessedHero guess;
};

/// The hero who casts a hero spell of a side in a model: our own hero, or the guess of the enemy's
struct SideCaster
{
	const CGHeroInstance * hero = nullptr;
	std::optional<GuessedHeroCaster> guessed;

	const spells::Caster * get() const { return hero ? static_cast<const spells::Caster *>(hero) : guessed ? &*guessed : nullptr; }
};

/// The hero of a side, when this view of the battle may know its spellbook (our own side, as a player sees it)
const CGHeroInstance * knownHero(const HypotheticBattle & hb, BattleSide heroSide);

SideCaster sideCaster(HypotheticBattle & hb, BattleSide heroSide, const std::optional<MCTSAction::GuessedHero> & guess)
{
	SideCaster result;
	if(guess)
	{
		if(heroSide != BattleSide::NONE && !seesSide(hb, heroSide))
			result.guessed.emplace(hb.sideToPlayer(heroSide), heroSide, &hb, *guess);
	}
	else
		result.hero = knownHero(hb, heroSide);
	return result;
}

/// Node of the search tree. Rewards are stored from the searching side's point of view.
struct Node
{
	int parent = -1;
	MCTSAction action; // action that led here from the parent
	bool actionsKnown = false;
	// every action seen in this node so far, in the order first seen: the tree is open-loop (damage, luck and morale
	// make the same actions end in different states), so who acts here and what it may do depends on the descent
	std::vector<MCTSAction> actions;
	std::vector<int> children; // children[i] was reached by actions[i], -1 while untried
	std::vector<int> actionAvailable; // actionAvailable[i]: descents through this node in which actions[i] could be made, tried or not
	BattleSide mover = BattleSide::NONE; // the side of the first unit seen acting in this node
	bool terminal = false;
	int visits = 0;
	int available = 0; // descents through the parent in which this node's action could be made
	double total = 0;
	double total2 = 0; // sum of the squared rewards
	int depth = 0;
};

/// An action a player sees in the battle: who acted, how, and each destination as a unit (-1: none) and its hex
struct SeenAction
{
	BattleActionID type = BattleActionID::NONE;
	BattleSide side = BattleSide::NONE;
	int32_t unitId = -1;
	SpellID spell = SpellID::NONE;
	std::vector<std::pair<int32_t, BattleHex>> aims;
};

bool aimIs(const std::pair<int32_t, BattleHex> & seen, uint32_t unitId, BattleHex hex)
{
	return seen.first >= 0 ? seen.first == static_cast<int32_t>(unitId) : seen.second == hex;
}

/// Whether a seen action is the action of a tree edge from a node where `mover` acts. Without exactHex a melee attack
/// on the same unit from another hex also counts.
bool sameAction(const MCTSAction & a, BattleSide mover, const SeenAction & s, bool exactHex)
{
	if(a.kind == MCTSAction::Kind::HERO_SPELL)
	{
		if(s.type != BattleActionID::HERO_SPELL || s.side != mover || s.spell != a.spell)
			return false;
		if(a.aims.empty())
			return true;
		if(a.aims.size() != s.aims.size())
			return false;
		for(size_t i = 0; i < a.aims.size(); ++i)
			if(a.aims[i].first >= 0 ? s.aims[i].first != a.aims[i].first : s.aims[i].second != a.aims[i].second)
				return false;
		return true;
	}
	if(s.unitId != static_cast<int32_t>(a.unitId))
		return false;
	switch(a.kind)
	{
	case MCTSAction::Kind::ATTACK:
		if(a.shooting)
			return s.type == BattleActionID::RANGED_ATTACK && !s.aims.empty() && aimIs(s.aims.front(), a.targetId, a.defenderPos);
		// meleeAttack.lua and the attacks built on it: the hex to attack from, then the defender
		if(s.type != BattleActionID::MELEE_ATTACK && s.type != BattleActionID::MELEE_ATTACK_AND_RETURN && s.type != BattleActionID::LONG_WEAPON_ATTACK)
			return false;
		return s.aims.size() >= 2 && (!exactHex || s.aims[0].second == a.from) && aimIs(s.aims[1], a.targetId, a.defenderPos);
	case MCTSAction::Kind::MOVE:
		return s.type == BattleActionID::MOVE && !s.aims.empty() && s.aims.back().second == a.from;
	case MCTSAction::Kind::DEFEND:
		return s.type == BattleActionID::DEFEND;
	case MCTSAction::Kind::WAIT:
		return s.type == BattleActionID::WAIT;
	case MCTSAction::Kind::HEAL:
		return s.type == BattleActionID::HEAL && (a.automaticTarget || s.aims.empty() || aimIs(s.aims.front(), a.targetId, BattleHex::INVALID));
	case MCTSAction::Kind::CATAPULT:
		return s.type == BattleActionID::CATAPULT;
	case MCTSAction::Kind::CREATURE_SPELL:
		if(a.randomSpell)
			return s.type == BattleActionID::RANDOM_SPELL && !s.aims.empty() && !a.aims.empty() && aimIs(s.aims.front(), a.aims.front().first, a.aims.front().second);
		if(s.type != BattleActionID::UNIT_SPELL || s.spell != a.spell)
			return false;
		if(a.aims.empty())
			return true;
		if(a.aims.size() != s.aims.size())
			return false;
		for(size_t i = 0; i < a.aims.size(); ++i)
			if(a.aims[i].first >= 0 ? s.aims[i].first != a.aims[i].first : s.aims[i].second != a.aims[i].second)
				return false;
		return true;
	default:
		return false;
	}
}

/// Whether two actions are the same edge (the estimates that ranked them aside)
bool sameEdge(const MCTSAction & a, const MCTSAction & b)
{
	return a.kind == b.kind && a.unitId == b.unitId && a.targetId == b.targetId && a.shooting == b.shooting && a.from == b.from
		&& a.defenderPos == b.defenderPos && a.spell == b.spell && a.aims == b.aims && a.guessedHero.has_value() == b.guessedHero.has_value()
		&& a.automaticTarget == b.automaticTarget;
}

/// The child of `node` whose edge is the seen action, or -1
int seenChild(const std::vector<Node> & nodes, int node, const SeenAction & s)
{
	const Node & n = nodes[node];
	if(!n.actionsKnown || n.terminal)
		return -1;
	for(const bool exactHex : {true, false})
		for(size_t i = 0; i < n.actions.size(); ++i)
			if(n.children[i] >= 0 && sameAction(n.actions[i], n.mover, s, exactHex))
				return n.children[i];
	return -1;
}

/// The node the seen actions lead to from the root, or -1 when one of them is not an edge of the tree
int followSeen(const std::vector<Node> & nodes, const std::vector<SeenAction> & seen)
{
	if(nodes.empty() || seen.empty())
		return -1;
	int node = 0;
	for(const auto & s : seen)
	{
		// bad morale has no edge: the model rolls it when the unit's turn comes
		if(s.type == BattleActionID::BAD_MORALE)
			continue;
		int next = -1;
		// a unit action seen after the hero did not cast is under the NO_CAST edge of that unit, which no seen action shows
		if(s.type != BattleActionID::HERO_SPELL && nodes[node].actionsKnown && !nodes[node].terminal)
		{
			const Node & n = nodes[node];
			for(size_t i = 0; i < n.actions.size() && next < 0; ++i)
				if(n.children[i] >= 0 && n.actions[i].kind == MCTSAction::Kind::NO_CAST && static_cast<int32_t>(n.actions[i].unitId) == s.unitId)
					next = seenChild(nodes, n.children[i], s);
		}
		if(next < 0)
			next = seenChild(nodes, node, s);
		if(next < 0)
			return -1;
		node = next;
	}
	return node;
}

/// The subtree under `top` as a tree of its own. Its root gets `rootActions`, the actions of the real state, and keeps
/// the child of `top` for each of them that `top` has, with its statistics.
std::vector<Node> subtree(const std::vector<Node> & nodes, int top, const std::vector<MCTSAction> & rootActions)
{
	std::vector<Node> result(1);
	result[0].actionsKnown = true;
	result[0].actions = rootActions;
	result[0].mover = nodes[top].mover;
	result[0].children.assign(rootActions.size(), -1);
	result[0].actionAvailable.assign(rootActions.size(), 0);

	// a root action keeps the availability count of the same action of `top`, tried or not; an inner node keeps its own
	// counts with the rest of the node
	std::vector<std::pair<int, int>> copied; // (index in nodes, index in result)
	const Node & old = nodes[top];
	for(size_t i = 0; i < rootActions.size(); ++i)
		for(size_t j = 0; j < old.actions.size(); ++j)
		{
			if(!sameEdge(rootActions[i], old.actions[j]))
				continue;
			result[0].actionAvailable[i] = old.actionAvailable[j];
			if(old.children[j] >= 0)
			{
				copied.emplace_back(old.children[j], static_cast<int>(result.size()));
				result[0].children[i] = static_cast<int>(result.size());
				result[0].visits += nodes[old.children[j]].visits;
				result[0].total += nodes[old.children[j]].total;
				result[0].total2 += nodes[old.children[j]].total2;
				result.push_back(nodes[old.children[j]]);
				result.back().parent = 0;
				break;
			}
		}

	for(size_t k = 0; k < copied.size(); ++k)
	{
		const auto [from, to] = copied[k];
		result[to].depth = result[result[to].parent].depth + 1;
		for(size_t c = 0; c < nodes[from].children.size(); ++c)
		{
			const int child = nodes[from].children[c];
			if(child < 0)
				continue;
			copied.emplace_back(child, static_cast<int>(result.size()));
			result[to].children[c] = static_cast<int>(result.size());
			result.push_back(nodes[child]);
			result.back().parent = to;
		}
	}
	return result;
}

/// UCB1 score of a child: its mean reward for the side that picks, plus the exploration term
double ucb1(double mean, int available, int visits, double c)
{
	return mean + c * std::sqrt(std::log(std::max(1, available)) / std::max(1, visits));
}

/// The position in legalIndex of the tried legal child with the highest UCB1 score, -1 when no legal action has a child.
/// The availability of a child is its own Node::available, or with `perAction` the node's Node::actionAvailable.
int bestByUcb1(const std::vector<Node> & tree, int node, const std::vector<int> & legalIndex, bool ourTurn, double c, bool perAction)
{
	const Node & n = tree[node];
	int best = -1;
	double bestScore = -1;
	for(size_t k = 0; k < legalIndex.size(); ++k)
	{
		const int childIndex = n.children[legalIndex[k]];
		if(childIndex < 0)
			continue;
		const Node & child = tree[childIndex];
		double mean = child.total / std::max(1, child.visits);
		if(!ourTurn)
			mean = 1.0 - mean;
		const int available = perAction ? n.actionAvailable[legalIndex[k]] : child.available;
		const double score = ucb1(mean, available, child.visits, c);
		if(score > bestScore)
		{
			bestScore = score;
			best = static_cast<int>(k);
		}
	}
	return best;
}

/// The step a descent takes from a node: the position of the action in the legal list, and whether it adds a child
struct ChildChoice
{
	int legal = -1;
	bool expand = false;
};

/// Progressive widening: how many children, besides the always-keep ones, a node visited `visits` times may have.
/// `heroNode` when the node lists NO_CAST in this descent: its casts are many and the choice comes once a unit's turn,
/// so it has a C of its own
int widenLimit(const CMCTSBattleAI::Settings & settings, int visits, bool heroNode)
{
	const double c = heroNode ? settings.heroWidenC : settings.widenC;
	const double k = std::ceil(c * std::pow(visits + 1.0, settings.widenAlpha));
	return static_cast<int>(std::clamp(k, 1.0, 1e9));
}

/// Whether the cast child of a decision's hero node is clearly better than its NO_CAST child. A child is judged by the
/// unit's actions under it where they have the visits, not by its own mean: that mean mixes in every unit action tried
/// under it, and NO_CAST, visited more, has more of them tried. The cast's line is its most visited unit action, the
/// one that would be played; NO_CAST's is its unit action of the highest mean, so that a doubt goes to not casting. A
/// line with fewer than two visits, too few for the sample variance of its rewards, gives way to its child itself. The
/// cast is better when the mean reward of its line is above NO_CAST's by more than `minGain` and by more than `margin`
/// standard errors of the difference of the two means. When one side has a single visit (UCB1 leaves NO_CAST at one
/// when the cast is far better), its variance is taken to be the other side's
bool castBeatsNoCast(const std::vector<Node> & tree, int cast, int noCast, double margin, double minGain)
{
	auto mean = [&tree](int node) { return tree[node].total / tree[node].visits; };
	// the sample variance of a node's rewards, or none with fewer than two visits
	auto variance = [&tree, &mean](int node) -> std::optional<double>
	{
		const Node & n = tree[node];
		if(n.visits < 2)
			return std::nullopt;
		return std::max(0.0, (n.total2 - n.visits * mean(node) * mean(node)) / (n.visits - 1));
	};
	int castLine = -1;
	for(const int child : tree[cast].children)
		if(child >= 0 && (castLine < 0 || tree[child].visits > tree[castLine].visits))
			castLine = child;
	if(castLine < 0 || tree[castLine].visits < 2)
		castLine = cast;
	int noCastLine = -1;
	for(const int child : tree[noCast].children)
		if(child >= 0 && tree[child].visits >= 2 && (noCastLine < 0 || mean(child) > mean(noCastLine)))
			noCastLine = child;
	if(noCastLine < 0)
		noCastLine = noCast;

	const auto castVariance = variance(castLine);
	const auto noCastVariance = variance(noCastLine);
	if(!castVariance && !noCastVariance)
		return false;
	const double error = std::sqrt(castVariance.value_or(*noCastVariance) / tree[castLine].visits + noCastVariance.value_or(*castVariance) / tree[noCastLine].visits);
	const double gain = mean(castLine) - mean(noCastLine);
	return gain > minGain && gain > margin * error;
}

/// The child a descent takes from `node`, whose legal actions in this state are legalIndex (indices in Node::actions);
/// `ourTurn` when the searching side acts in the node; `decisionRoot` when the node lists the actions of the decision:
/// the root, or the root's NO_CAST child. `ranks` has the rankActions result of every legal action, by position in
/// legalIndex; only PROGRESSIVE_WIDENING reads it.
ChildChoice chooseChild(const std::vector<Node> & tree, int node, const std::vector<int> & legalIndex, const std::vector<MCTSActionRank> & ranks, bool ourTurn, bool decisionRoot, const CMCTSBattleAI::Settings & settings)
{
	switch(settings.selection)
	{
	case CMCTSBattleAI::Settings::Selection::EXPAND_ALL:
		for(size_t k = 0; k < legalIndex.size(); ++k)
			if(tree[node].children[legalIndex[k]] < 0)
				return {static_cast<int>(k), true};
		// with the number of descents in which a child was available in place of the parent's visits (single-observer ISMCTS)
		return {bestByUcb1(tree, node, legalIndex, ourTurn, settings.exploration, false), false};
	case CMCTSBattleAI::Settings::Selection::PROGRESSIVE_WIDENING:
	{
		const Node & n = tree[node];
		const bool heroNode = std::ranges::any_of(legalIndex, [&n](int i) { return n.actions[i].kind == MCTSAction::Kind::NO_CAST; });
		const int expand = CMCTSBattleAI::widenStep(n.children, legalIndex, ranks, n.visits, decisionRoot, settings, heroNode);
		if(expand >= 0)
			return {expand, true};
		return {bestByUcb1(tree, node, legalIndex, ourTurn, settings.exploration, true), false};
	}
	}
	throw std::logic_error("unknown MCTS selection strategy");
}

/// The server's AutomaticActions::chooseBadMoraleAction: a unit with negative morale may lose its turn
bool rollBadMorale(const StackWithBonuses & unit, const MCTSChance & chance)
{
	if(!chance.luckMorale || !chance.rng)
		return false;
	const int morale = unit.moraleVal();
	if(unit.hadMorale || unit.waited() || morale >= 0)
		return false;
	return chance.rollTable(chance.badMoraleChance, chance.moraleDice, -morale);
}

void finishTurn(std::shared_ptr<HypotheticBattle> hb, BattleSide sideThatMoved, DamageCache & cache, const MCTSChance & chance);
/// automatic: an action the server makes by itself (a berserk unit's attack, a war machine its hero does not control).
/// BattleProcessor::makeAutomaticBattleAction skips BattleFlowProcessor::onActionMade, so no good morale follows it
bool performAction(std::shared_ptr<HypotheticBattle> hb, const MCTSAction & action, DamageCache & cache, const MCTSChance & chance, bool automatic = false);

/// An action the server makes for the unit by itself (AutomaticActions), as an action of the model.
/// Empty when the unit skips its turn.
std::optional<MCTSAction> modelAction(HypotheticBattle & hb, const battle::Unit & unit, const BattleAction & ba)
{
	const battle::Target target = ba.getTarget(&hb);

	MCTSAction a;
	a.unitId = unit.unitId();
	if(ba.actionType == BattleActionID::HEAL)
	{
		a.kind = MCTSAction::Kind::HEAL;
		a.automaticTarget = target.empty() || !target[0].unitValue;
		if(!a.automaticTarget)
			a.targetId = target[0].unitValue->unitId();
		return a;
	}
	if(ba.actionType == BattleActionID::CATAPULT)
	{
		a.kind = MCTSAction::Kind::CATAPULT;
		return a;
	}
	if(ba.actionType == BattleActionID::RANGED_ATTACK && !target.empty())
	{
		const battle::Unit * defender = target[0].unitValue ? target[0].unitValue : hb.battleGetUnitByPos(target[0].hexValue, true);
		if(!defender)
			return std::nullopt;
		a.kind = MCTSAction::Kind::ATTACK;
		a.shooting = true;
		a.targetId = defender->unitId();
		a.defenderPos = defender->getPosition();
		return a;
	}
	if(ba.actionType == BattleActionID::MOVE && !target.empty())
	{
		a.kind = MCTSAction::Kind::MOVE;
		a.from = target[0].hexValue;
		return a;
	}
	if(ba.isUnitAction() && target.size() >= 2)
	{
		// a melee attack: the hex to attack from, then the attacked hex
		const battle::Unit * defender = hb.battleGetUnitByPos(target[1].hexValue, true);
		if(!defender)
			return std::nullopt;
		a.kind = MCTSAction::Kind::ATTACK;
		a.targetId = defender->unitId();
		a.from = target[0].hexValue;
		a.defenderPos = target[1].hexValue;
		const auto reachability = hb.getReachability(&unit);
		a.distance = a.from == unit.getPosition() ? 0 : static_cast<int>(reachability.distances[a.from.toInt()]);
		return a;
	}
	return std::nullopt;
}

/// AutomaticActions::chooseBerserkAction as an action of the model: the unit attacks the nearest unit of either side,
/// or walks towards it. Empty when the unit skips its turn.
std::optional<MCTSAction> berserkAction(HypotheticBattle & hb, const battle::Unit & unit)
{
	return modelAction(hb, unit, AutomaticActions::chooseBerserkAction(hb, unit));
}

void finishTurnOnce(std::shared_ptr<HypotheticBattle> hb, BattleSide sideThatMoved)
{
	hb->resetActiveUnit();
	// BattleFlowProcessor::onActionMade: the gate follows the units after every action, and a unit whose binder
	// died or moved away is freed
	hb->updateGateState();
	hb->removeBrokenBindings();

	if(hb->battleIsFinished())
		return;

	std::vector<battle::Units> queue;
	hb->battleGetTurnOrder(queue, 1, 0, 0, sideThatMoved);

	if(queue.empty())
		return; // nobody can ever move again

	if(queue.front().empty())
	{
		// everybody acted in this round
		hb->nextRound();
		queue.clear();
		hb->battleGetTurnOrder(queue, 1, 0, 0, sideThatMoved);
		if(queue.empty() || queue.front().empty())
			return;
	}

	const battle::Unit * next = queue.front().front();
	// BattleFlowProcessor::getNextStack: regeneration comes before everything else
	hb->regenerateUnit(next->unitId());

	// BattleFlowProcessor::activateNextStack: dead ghosts leave before the next unit acts
	hb->removeGhosts();
	hb->nextTurn(next->unitId(), BattleUnitTurnReason::TURN_QUEUE);
}

void finishTurn(std::shared_ptr<HypotheticBattle> hb, BattleSide sideThatMoved, DamageCache & cache, const MCTSChance & chance)
{
	finishTurnOnce(hb, sideThatMoved);

	// turns the server plays by itself (BattleFlowProcessor::tryMakeAutomaticAction): a unit with bad morale loses
	// its turn, a berserk unit attacks the nearest unit, a unit that rolls fear of an enemy loses its turn.
	// Bounded, every unit gets at most a few turns per round.
	for(int guard = 0; guard < 64 && !hb->battleIsFinished(); ++guard)
	{
		const battle::Unit * active = hb->battleActiveUnit();
		if(!active)
			return;
		auto state = hb->getForUpdate(active->unitId());
		const BattleSide unitSide = state->unitSide();

		if(rollBadMorale(*state, chance))
		{
			state->setTurnStatus(battle::UnitTurnStatus::ACTED);
			finishTurnOnce(hb, unitSide);
			continue;
		}

		if(state->hasBonusOfType(BonusType::ATTACKS_NEAREST_CREATURE))
		{
			const auto forced = berserkAction(*hb, *state);
			if(forced)
				performAction(hb, *forced, cache, chance, true);
			else
				state->setTurnStatus(battle::UnitTurnStatus::ACTED);
			finishTurnOnce(hb, unitSide);
			continue;
		}

		// AutomaticActions::chooseWarMachineAction: a war machine whose hero does not control it acts by its own
		// rule (a ballista or tower shoots the server's pick, a tent heals the most wounded unit, a catapult shoots)
		std::optional<ChanceGenerator> generator;
		if(chance.rng)
			generator.emplace(*chance.rng);
		if(const auto automatic = hb->automaticWarMachineAction(*state, generator ? &*generator : nullptr))
		{
			const auto forced = modelAction(*hb, *state, *automatic);
			if(forced)
				performAction(hb, *forced, cache, chance, true);
			else
				state->setTurnStatus(battle::UnitTurnStatus::ACTED);
			finishTurnOnce(hb, unitSide);
			continue;
		}

		// BattleFlowProcessor::stackTurnTrigger: a broken binding, poison and mana drain, then fear of an enemy,
		// which makes the unit skip its turn
		hb->startUnitTurn(state->unitId());
		if(!state->alive())
		{
			finishTurnOnce(hb, unitSide);
			continue;
		}
		if(chance.luckMorale && chance.rng && state->hasBonusOfType(BonusType::FEARFUL)
			&& chance.rollPercent(state->valOfBonuses(BonusType::FEARFUL)))
		{
			state->fear = true;
			state->setTurnStatus(battle::UnitTurnStatus::ACTED);
			finishTurnOnce(hb, unitSide);
			continue;
		}

		return;
	}
}

/// One attack of attackerId on defenderId with rolled damage, as BattleActionProcessor::makeAttack does it:
/// the primary target and every secondary target of a multi-hex attack get their own damage roll.
/// Returns false if the attack did not happen because one of the two units is dead.
bool strike(HypotheticBattle & hb, uint32_t attackerId, uint32_t defenderId, BattleHex targetHex, int distance, bool ranged, bool counter, const MCTSChance & chance, int attackIndex = 0)
{
	auto attacker = hb.getForUpdate(attackerId);
	auto defender = hb.getForUpdate(defenderId);
	if(!attacker->alive() || !defender->alive())
		return false;

	const battle::Units attacked = CMCTSBattleAI::attackedUnits(hb, attacker.get(), targetHex, ranged);

	std::vector<std::pair<std::shared_ptr<StackWithBonuses>, bool>> victims; // state, secondary
	victims.emplace_back(defender, false);
	for(const auto * u : attacked)
		if(u->unitId() != attackerId && u->unitId() != defenderId && u->alive())
			victims.emplace_back(hb.getForUpdate(u->unitId()), true);

	// BattleActionProcessor::collectSecondaryTargets: a shot of a unit with a spell-like attack (lich, magog) also
	// hits every unit in the spell's area around the target, own units included
	const auto areaBonus = attacker->getBonus(Selector::type()(BonusType::SPELL_LIKE_ATTACK));
	if(areaBonus && ranged && areaBonus->subtype.hasValue())
	{
		const CSpell * spell = areaBonus->subtype.as<SpellID>().toSpell();
		spells::BattleCast cast(&hb, attacker.get(), spells::Mode::SPELL_LIKE_ATTACK, spell);
		cast.setSpellLevel(areaBonus->val);
		spells::Target target;
		target.emplace_back(defender.get(), targetHex);
		for(const CStack * stack : spell->battleMechanics(&cast)->getAffectedStacks(target))
		{
			if(!stack || stack->unitId() == defenderId)
				continue;
			const bool already = vstd::contains_if(victims, [stack](const auto & v){ return v.first->unitId() == stack->unitId(); });
			auto unit = hb.getForUpdate(stack->unitId());
			if(!already && unit->alive())
				victims.emplace_back(unit, true);
		}
	}

	// BattleActionProcessor::rollAttackFlags
	bool lucky = false;
	bool unlucky = false;
	bool deathBlow = false;
	bool doubleDamage = false;
	if(chance.luckMorale)
	{
		const int luck = attacker->luckVal();
		lucky = luck > 0 && chance.rollTable(chance.goodLuckChance, chance.luckDice, luck);
		unlucky = luck < 0 && chance.rollTable(chance.badLuckChance, chance.luckDice, -luck);
		deathBlow = chance.rollPercent(attacker->valOfBonuses(BonusType::DOUBLE_DAMAGE_CHANCE));
		// hero artillery skill doubles ballista damage. As on the server, the skill is that of the hero of the unit's
		// own side, also while the unit is hypnotized. The enemy hero's secondary skills are hidden from the player
		// (VCMI shows only what they do to the units), so for an enemy ballista the model does not know the skill
		const BattleSide unitSide = attacker->unitSide();
		const BattleSide viewSide = hb.battleGetMySide();
		const bool known = viewSide == BattleSide::ALL_KNOWING || viewSide == unitSide;
		const auto * hero = known ? hb.battleGetFightingHero(unitSide) : nullptr;
		if(hero)
			doubleDamage = chance.rollPercent(hero->valOfBonuses(BonusType::BONUS_DAMAGE_CHANCE, BonusSubtypeID(attacker->creatureId())));
	}

	// BattleActionProcessor::makeAttack: the reactions to the hit are collected before it lands, so a unit that dies
	// to it still answers with the abilities it had
	BattleEventPayload payload;
	payload.ranged = ranged;
	payload.isCounter = counter;
	payload.attackIndex = attackIndex;
	std::vector<HypotheticBattle::EventTrigger> reactions;
	hb.collectEventTriggers(reactions, BattleEventType::AFTER_ATTACK, attacker.get(), defender.get());

	for(auto & [victim, secondary] : victims)
	{
		if(!victim->alive())
			continue;
		BattleAttackInfo bai(attacker.get(), victim.get(), distance, ranged);
		bai.deathBlow = deathBlow;
		bai.doubleDamage = doubleDamage;
		bai.luckyStrike = lucky && (!secondary || chance.luckyStrikeAffectsAll);
		bai.unluckyStrike = unlucky;
		const DamageEstimation range = hb.calculateDmgRange(bai);
		int64_t damage = CMCTSBattleAI::rollDamage(range.damage, attacker->getCount(), *chance.rng);

		// BattleActionProcessor::applyBattleEffects: what the scripts learn about the hit
		AttackedTarget target;
		target.unit = victim.get();
		target.healthBeforeAttack = victim->getAvailableHealth();
		target.damageBeforeDefense = range.damage.max > 0 ? damage * range.damageBeforeDefense.max / range.damage.max : 0;
		hb.collectEventTriggers(reactions, BattleEventType::AFTER_ATTACKED, victim.get(), attacker.get());

		const int32_t countBefore = victim->getCount();
		const bool dies = damage >= victim->getAvailableHealth();
		if(dies)
			hb.noteDeath(victim.get(), attacker.get(), std::min<int64_t>(damage, victim->getAvailableHealth()), countBefore);
		victim->damage(damage);
		victim->removeUnitBonus(Bonus::UntilBeingAttacked);

		target.damage = damage;
		target.killed = countBefore - victim->getCount();
		payload.targets.push_back(target);

		hb.unitStateChanged(victim->unitId(), true);

		// BattleActionProcessor::makeAttack: a unit hit beside the target took indirect damage
		if(secondary)
			victim->removeUnitBonus(Bonus::UntilTakingIndirectDamage);
	}

	attacker->afterAttack(ranged, counter);
	attacker->removeUnitBonus(Bonus::UntilAttack);
	if(!counter)
		attacker->removeUnitBonus(Bonus::UntilOwnAttack);

	// BattleActionProcessor::handleAfterAttackCasting: blinding, petrifying, cursing and the like after every attack
	if(attacker->hasBonusOfType(BonusType::SPELL_AFTER_ATTACK))
	{
		std::optional<ChanceGenerator> generator;
		if(chance.rng)
			generator.emplace(*chance.rng);
		hb.setRandomGenerator(generator ? &*generator : nullptr);
		hb.castAfterAttack(attackerId, defenderId, ranged);
		hb.setRandomGenerator(nullptr);
	}


	// BattleActionProcessor::runEventTriggers after the hit: life drain, death stare, fire shield and the other
	// reactions of both sides run with the server's scripts, in the order of their priority
	if(!reactions.empty())
	{
		ChanceGenerator generator(*chance.rng);
		hb.setRandomGenerator(&generator);
		hb.runEventTriggers(reactions, payload);
		hb.setRandomGenerator(nullptr);
	}
	return true;
}

/// A whole attack action with rolled damage, in the order of BattleActionProcessor::performAttackSequence
/// (melee) and makeRangedAttack (shooting): first strike, the attacks, one retaliation, double attacks.
/// BattleActionProcessor::performAttackSequence: the bonuses that end after a full sequence of attacks and counterattacks
/// (UNTIL_AFTER_ATTACK_SEQUENCE). Taken before the sequence, so that those it adds, such as Blind, survive it
std::vector<Bonus> bonusesUntilAfterAttackSequence(const battle::Unit & unit)
{
	std::vector<Bonus> result;
	// the list is built per call and its temporary pointer dies before the loop: keep the pointer in a local
	const auto bonuses = unit.getAllBonuses(Bonus::untilAfterAttackSequence);
	for(const auto & bonus : *bonuses)
		result.push_back(*bonus);
	return result;
}

void removeBonusesAfterAttackSequence(HypotheticBattle & hb, uint32_t unitId, const std::vector<Bonus> & bonuses)
{
	if(!bonuses.empty())
		hb.removeUnitBonus(unitId, bonuses);
}

void resolveAttack(HypotheticBattle & hb, const MCTSAction & action, [[maybe_unused]] DamageCache & cache, const MCTSChance & chance)
{
	const uint32_t attackerId = action.unitId;
	const uint32_t defenderId = action.targetId;

	if(!action.shooting)
	{
		auto attacker = hb.getForUpdate(attackerId);
		auto defender = hb.getForUpdate(defenderId);
		// meleeAttack.lua: where the unit started and how far it could go, for a unit that returns after the strike
		const BattleHex startPosition = attacker->getPosition();
		const int startMovementRange = static_cast<int>(attacker->getMovementRange(0));
		const bool moves = action.from.isValid() && action.from != attacker->getPosition();
		// an action planned in another state of the battle may no longer reach its target here; the server
		// would refuse such an attack, so nothing happens
		if(!hb.isMeleeAttackPossible(attacker.get(), defender.get(), moves ? action.from : attacker->getPosition(), defender->getPosition()))
			return;
		// the unit walks as on the server (meleeAttack.lua): an obstacle on the way, such as quicksand or a mine,
		// stops it, and then the attack is cancelled while the action still counts as made
		if(moves && !hb.moveUnitAlongPath(attackerId, action.from))
			return;
		if(!hb.isMeleeAttackPossible(attacker.get(), defender.get(), attacker->getPosition(), defender->getPosition()))
			return;

		static const auto firstStrikeSelector = Selector::typeSubtype(BonusType::FIRST_STRIKE, BonusCustomSubtype::damageTypeAll)
			.Or(Selector::typeSubtype(BonusType::FIRST_STRIKE, BonusCustomSubtype::damageTypeMelee));

		const int totalAttacks = attacker->getTotalAttacks(false);
		const bool firstStrike = defender->hasBonus(firstStrikeSelector) && !defender->hasBonusOfType(BonusType::NOT_ACTIVE);
		const bool retaliationAllowed = !attacker->hasBonusOfType(BonusType::BLOCKS_RETALIATION) && !attacker->isInvincible();
		// the server attacks the hex the defender stands on (makeAutomaticAttack is given defenderPos)
		const BattleHex targetHex = action.defenderPos.isValid() && defender->coversPos(action.defenderPos) ? action.defenderPos : defender->getPosition();

		const auto attackerBonusesToRemove = bonusesUntilAfterAttackSequence(*attacker);
		const auto defenderBonusesToRemove = bonusesUntilAfterAttackSequence(*defender);

		for(int i = 0; i < totalAttacks; ++i)
		{
			if(i == 0 && firstStrike && defender->ableToRetaliate() && retaliationAllowed)
				strike(hb, defenderId, attackerId, attacker->getPosition(), 0, false, true, chance);

			if(attacker->alive() && !attacker->hasBonusOfType(BonusType::NOT_ACTIVE) && defender->alive())
				strike(hb, attackerId, defenderId, targetHex, i ? 0 : action.distance, false, false, chance, i);

			if(attacker->alive() && retaliationAllowed && i == 0 && !firstStrike && defender->alive() && defender->ableToRetaliate())
				strike(hb, defenderId, attackerId, attacker->getPosition(), 0, false, true, chance);
		}
		removeBonusesAfterAttackSequence(hb, attackerId, attackerBonusesToRemove);
		removeBonusesAfterAttackSequence(hb, defenderId, defenderBonusesToRemove);


		// meleeAttackAndReturn.lua: a RETURN_AFTER_STRIKE unit (harpies) goes back towards where it started; speed lost
		// during the attack shortens the way back, which starts at the position to return to
		if(attacker->alive()
			&& attacker->getPosition() != startPosition
			&& attacker->hasBonusOfType(BonusType::RETURN_AFTER_STRIKE)
			&& !attacker->hasBonusOfType(BonusType::NOT_ACTIVE)
			&& !attacker->hasBonusOfType(BonusType::BIND_EFFECT))
		{
			const auto path = hb.getPath(attacker->getPosition(), startPosition, attacker.get()).first;
			const int stepsLost = std::max(0, startMovementRange - static_cast<int>(attacker->getMovementRange(0)));
			if(stepsLost < static_cast<int>(path.size()))
				hb.moveUnitAlongPath(attackerId, path[stepsLost]);
		}

		// attacking without moving triggers the obstacle under the attacker; a unit that moved was charged on the way
		if(!moves)
			hb.triggerObstaclesUnder(attackerId);
		return;
	}

	auto attacker = hb.getForUpdate(attackerId);
	auto defender = hb.getForUpdate(defenderId);
	const BattleHex targetHex = defender->getPosition();

	static const auto firstStrikeRangedSelector = Selector::typeSubtype(BonusType::FIRST_STRIKE, BonusCustomSubtype::damageTypeAll)
		.Or(Selector::typeSubtype(BonusType::FIRST_STRIKE, BonusCustomSubtype::damageTypeRanged));
	const bool firstStrike = defender->hasBonus(firstStrikeRangedSelector) && !defender->hasBonusOfType(BonusType::NOT_ACTIVE);

	if(!firstStrike && attacker->shots.canUse())
		strike(hb, attackerId, defenderId, targetHex, 0, true, false, chance);

	// BattleActionProcessor::makeShooting takes these after the opening shot
	const auto attackerBonusesToRemove = bonusesUntilAfterAttackSequence(*attacker);
	const auto defenderBonusesToRemove = bonusesUntilAfterAttackSequence(*defender);

	if(defender->alive()
		&& defender->hasBonusOfType(BonusType::RANGED_RETALIATION)
		&& !attacker->hasBonusOfType(BonusType::BLOCKS_RANGED_RETALIATION)
		&& defender->ableToRetaliate()
		&& hb.battleCanShoot(defender.get(), attacker->getPosition())
		&& attacker->alive())
	{
		strike(hb, defenderId, attackerId, attacker->getPosition(), 0, true, true, chance);
	}

	const int totalRangedAttacks = attacker->getTotalAttacks(true);
	for(int i = firstStrike ? 0 : 1; i < totalRangedAttacks; ++i)
		if(attacker->alive() && defender->alive() && attacker->shots.canUse())
			strike(hb, attackerId, defenderId, targetHex, 0, true, false, chance, i);

	removeBonusesAfterAttackSequence(hb, attackerId, attackerBonusesToRemove);
	removeBonusesAfterAttackSequence(hb, defenderId, defenderBonusesToRemove);

	// rangedAttack.lua: the obstacle under the shooter triggers after the shot
	hb.triggerObstaclesUnder(attackerId);
}

}

struct CMCTSBattleAI::SearchTree
{
	BattleID battleID = BattleID::NONE;
	std::vector<Node> nodes;
	double ownStart = 1; // the army values the rewards in nodes are relative to
	double enemyStart = 1;
	std::vector<SeenAction> seen; // since the decision that left this tree
};

void MCTSChance::loadTables(const IGameSettings & settings)
{
	goodMoraleChance = settings.getVector(EGameSettings::COMBAT_GOOD_MORALE_CHANCE);
	badMoraleChance = settings.getVector(EGameSettings::COMBAT_BAD_MORALE_CHANCE);
	goodLuckChance = settings.getVector(EGameSettings::COMBAT_GOOD_LUCK_CHANCE);
	badLuckChance = settings.getVector(EGameSettings::COMBAT_BAD_LUCK_CHANCE);
	moraleDice = settings.getInteger(EGameSettings::COMBAT_MORALE_DICE_SIZE);
	luckDice = settings.getInteger(EGameSettings::COMBAT_LUCK_DICE_SIZE);
	luckyStrikeAffectsAll = settings.getBoolean(EGameSettings::COMBAT_LUCKY_STRIKE_AFFECTS_ALL_TARGETS);
}

bool MCTSChance::rollTable(const std::vector<int> & chances, int dice, int value) const
{
	// GameRandomizer::rollMoraleLuck, with the expected chance in place of the server's hidden per-army bias
	if(value <= 0 || chances.empty() || dice <= 0)
		return false;
	const int success = chances[std::min<size_t>(chances.size(), value) - 1];
	if(success <= 0)
		return false;
	if(success >= dice)
		return true;
	return std::uniform_int_distribution<int>(1, dice)(*rng) <= success;
}

bool MCTSChance::rollPercent(int percentageChance) const
{
	// GameRandomizer::rollCombatAbility, without its bias
	if(percentageChance <= 0)
		return false;
	if(percentageChance >= 100)
		return true;
	return std::uniform_int_distribution<int>(1, 100)(*rng) <= percentageChance;
}

int64_t CMCTSBattleAI::rollDamage(const DamageRange & range, int32_t attackerCount, std::mt19937_64 & rng)
{
	// same as BattleInfo::getActualDamage on the server
	if(range.min == range.max)
		return range.min;
	std::uniform_int_distribution<int64_t> roll(range.min, range.max);
	const int32_t howMany = std::clamp<int32_t>(attackerCount, 1, 10);
	int64_t sum = 0;
	for(int32_t i = 0; i < howMany; ++i)
		sum += roll(rng);
	return sum / howMany;
}

uint64_t CMCTSBattleAI::iterationSeed(uint32_t seed, uint64_t decision, uint64_t iteration)
{
	// splitmix64 over the three numbers
	auto mix = [](uint64_t z)
	{
		z += 0x9e3779b97f4a7c15ULL;
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
		return z ^ (z >> 31);
	};
	return mix(mix(mix(seed) ^ decision) ^ iteration);
}

std::string MCTSAction::toString() const
{
	switch(kind)
	{
	case Kind::ATTACK:
		return (shooting ? "shoot " : "melee ") + std::to_string(targetId) + (shooting ? "" : " from " + std::to_string(from.toInt()));
	case Kind::MOVE:
		return "move " + std::to_string(from.toInt()) + " towards " + std::to_string(targetId);
	case Kind::HERO_SPELL:
	{
		std::string text = (guessedHero ? "enemy hero spell " : "hero spell ") + spell.toSpell()->getJsonKey();
		if(guessedHero)
			text += " level " + std::to_string(guessedHero->level);
		for(const auto & [id, hex] : aims)
			text += id >= 0 ? " unit " + std::to_string(id) : " hex " + std::to_string(hex.toInt());
		return text;
	}
	case Kind::CREATURE_SPELL:
	{
		std::string text = randomSpell ? "random spell" : "unit spell " + spell.toSpell()->getJsonKey();
		for(const auto & [id, hex] : aims)
			text += id >= 0 ? " unit " + std::to_string(id) : " hex " + std::to_string(hex.toInt());
		return text;
	}
	case Kind::WAIT:
		return "wait";
	case Kind::HEAL:
		return automaticTarget ? "heal most wounded" : "heal " + std::to_string(targetId);
	case Kind::CATAPULT:
		return "catapult shot";
	case Kind::NO_CAST:
		return "no hero cast";
	default:
		return "defend";
	}
}

CMCTSBattleAI::Settings CMCTSBattleAI::Settings::fromEnvironment()
{
	Settings s;
	s.iterations = std::stoi(envOr("VCMI_MCTS_ITERS", "100"));
	s.rolloutRounds = std::stoi(envOr("VCMI_MCTS_ROLLOUT_ROUNDS", "3"));
	s.seed = static_cast<uint32_t>(std::stoul(envOr("VCMI_MCTS_SEED", "1")));
	s.maxMs = std::stoi(envOr("VCMI_MCTS_MAX_MS", "2000"));
	s.statsFile = envOr("VCMI_MCTS_STATS", "");
	s.label = "duelseed=" + envOr("VCMI_DUEL_SEED", "?");
	s.predictSamples = std::stoi(envOr("VCMI_MCTS_PREDICT_SAMPLES", "0"));
	s.heroSpells = envOr("VCMI_MCTS_SPELLS", "1") != "0";
	s.enemyHeroSpells = envOr("VCMI_MCTS_ENEMY_SPELLS", "1") != "0";
	s.spellCandidates = std::stoi(envOr("VCMI_MCTS_SPELL_CANDIDATES", "4"));
	s.greedyRollouts = envOr("VCMI_MCTS_ROLLOUT", "greedy") != "random";
	s.rolloutEpsilon = std::stod(envOr("VCMI_MCTS_ROLLOUT_EPS", "0.1"));
	s.reuseTree = envOr("VCMI_MCTS_REUSE", "1") != "0";
	s.exploration = std::stod(envOr("VCMI_MCTS_C", "0.1"));
	const std::string rolloutSpells = envOr("VCMI_MCTS_ROLLOUT_SPELLS", "plan");
	s.rolloutSpells = rolloutSpells == "0" ? Settings::RolloutSpells::OFF : rolloutSpells == "eval" ? Settings::RolloutSpells::EVAL : Settings::RolloutSpells::PLAN;
	const std::string actionSet = envOr("VCMI_MCTS_ACTIONS", "all");
	s.actionSet = actionSet == "reduced" ? Settings::ActionSet::REDUCED : actionSet == "units" ? Settings::ActionSet::UNITS : Settings::ActionSet::ALL;
	const std::string selection = envOr("VCMI_MCTS_SELECT", "expandall");
	if(selection == "expandall")
		s.selection = Settings::Selection::EXPAND_ALL;
	else if(selection == "pw")
		s.selection = Settings::Selection::PROGRESSIVE_WIDENING;
	else
		throw std::runtime_error("VCMI_MCTS_SELECT: unknown strategy '" + selection + "'");
	if(s.selection == Settings::Selection::PROGRESSIVE_WIDENING)
	{
		s.widenC = envNumber("VCMI_MCTS_PW_C", 1);
		if(!(s.widenC > 0 && std::isfinite(s.widenC)))
			throw std::runtime_error("VCMI_MCTS_PW_C: must be above 0");
		s.widenAlpha = envNumber("VCMI_MCTS_PW_ALPHA", 0.5);
		if(!(s.widenAlpha >= 0 && s.widenAlpha <= 1))
			throw std::runtime_error("VCMI_MCTS_PW_ALPHA: must be from 0 to 1");
		const std::string keep = envOr("VCMI_MCTS_PW_KEEP", "1");
		if(keep == "0")
			s.widenKeep = Settings::WidenKeep::NONE;
		else if(keep == "root")
			s.widenKeep = Settings::WidenKeep::ROOT;
		else if(keep == "1")
			s.widenKeep = Settings::WidenKeep::EVERY_NODE;
		else
			throw std::runtime_error("VCMI_MCTS_PW_KEEP: unknown value '" + keep + "' (0, root or 1)");
	}
	const std::string heroLevel = envOr("VCMI_MCTS_HERO_LEVEL", "0");
	if(heroLevel == "0")
		s.heroLevel = false;
	else if(heroLevel == "1")
		s.heroLevel = true;
	else
		throw std::runtime_error("VCMI_MCTS_HERO_LEVEL: unknown value '" + heroLevel + "' (0 or 1)");
	// without progressive widening the hero's node tries every cast once before its NO_CAST child is tried again, so at
	// budgets below the number of casts the unit's action under NO_CAST is hardly searched
	if(s.heroLevel && s.selection != Settings::Selection::PROGRESSIVE_WIDENING)
		throw std::runtime_error("VCMI_MCTS_HERO_LEVEL: 1 needs VCMI_MCTS_SELECT pw");
	// the hero level's settings are read only with it, as the PW_ ones only with pw
	if(s.heroLevel)
	{
		s.heroWidenC = envNumber("VCMI_MCTS_PW_HERO_C", 0.5);
		if(!(s.heroWidenC > 0 && std::isfinite(s.heroWidenC)))
			throw std::runtime_error("VCMI_MCTS_PW_HERO_C: must be above 0");
		s.heroMargin = envNumber("VCMI_MCTS_HERO_MARGIN", 1);
		if(!(s.heroMargin >= 0 && std::isfinite(s.heroMargin)))
			throw std::runtime_error("VCMI_MCTS_HERO_MARGIN: must be 0 or above");
		s.heroMinGain = envNumber("VCMI_MCTS_HERO_MIN_GAIN", 0.005);
		if(!(s.heroMinGain >= 0 && s.heroMinGain < 1))
			throw std::runtime_error("VCMI_MCTS_HERO_MIN_GAIN: must be from 0 to below 1");
	}
	return s;
}

CMCTSBattleAI::CMCTSBattleAI()
	: CMCTSBattleAI(Settings::fromEnvironment())
{
}

CMCTSBattleAI::CMCTSBattleAI(const Settings & settings_)
	: settings(settings_), rng(settings_.seed)
{
}

CMCTSBattleAI::~CMCTSBattleAI() = default;

void CMCTSBattleAI::initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB)
{
	env = ENV;
	cb = CB;
}

void CMCTSBattleAI::initBattleInterface(std::shared_ptr<Environment> ENV, std::shared_ptr<CBattleCallback> CB, AutocombatPreferences)
{
	initBattleInterface(ENV, CB);
}

void CMCTSBattleAI::yourTacticPhase(const BattleID & battleID, int)
{
	cb->battleMakeTacticAction(battleID, BattleAction::makeEndTacticsPhase(cb->getBattle(battleID)->battleGetTacticsSide()));
}

void CMCTSBattleAI::battleStart(const BattleID & battleID, const CCreatureSet *, const CCreatureSet *, int3, const CGHeroInstance *, const CGHeroInstance *, BattleSide Side, bool)
{
	side = Side;
	enemyHero = MCTSEnemyHero();
	pendingEnemyCast.reset();
	searchTree.reset();
	// the enemy hero's mana at the start, so that the cost of a cast before any of our turns is seen too
	try
	{
		if(cb)
			refreshEnemyHero(battleID);
	}
	catch(const std::exception &)
	{
		// the battle is not open to this AI yet: the first turn looks
	}
}

MCTSEnemyHero::KnownSpell & MCTSEnemyHero::spell(SpellID id)
{
	for(auto & known : spells)
		if(known.id == id)
			return known;
	KnownSpell known;
	known.id = id;
	spells.push_back(known);
	return spells.back();
}

MCTSAction::GuessedHero MCTSEnemyHero::guessFor(const KnownSpell & known) const
{
	MCTSAction::GuessedHero guess;
	guess.level = std::clamp(typicalLevel, known.minLevel, std::max(known.minLevel, known.maxLevel));
	guess.power = power;
	guess.duration = known.duration > 0 ? known.duration : std::max(1, power);
	guess.damageScale = known.damageScale;
	return guess;
}

int32_t MCTSEnemyHero::typicalSchoolLevel(int32_t heroLevel)
{
	if(heroLevel < 5)
		return 0;
	if(heroLevel < 10)
		return 1;
	if(heroLevel < 15)
		return 2;
	return 3;
}

int32_t MCTSEnemyHero::massLevel(const SpellID & id)
{
	const CSpell * spell = id.toSpell();
	if(!spell)
		return -1;
	for(int32_t level = 0; level <= 3; ++level)
		if(CSpell::TargetInfo(spell, level, spells::Mode::HERO).massive)
			return level;
	return -1;
}

void CMCTSBattleAI::refreshEnemyHero(const BattleID & battleID)
{
	auto battle = cb->getBattle(battleID);
	const BattleSide enemySide = side == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
	const InfoAboutHero info = battle->battleGetHeroInfo(enemySide);
	if(!settings.enemyHeroSpells || !info.details || info.details->primskills.size() < 4)
	{
		enemyHero.side = BattleSide::NONE;
		return;
	}
	enemyHero.side = enemySide;
	enemyHero.power = info.details->primskills[static_cast<int>(PrimarySkill::SPELL_POWER)];
	enemyHero.mana = info.details->mana;

	// the hero's level from its window: a hero gains one primary skill point a level, over what its class starts with
	int32_t skills = 0;
	for(auto value : info.details->primskills)
		skills += value;
	int32_t initial = 0;
	if(info.hclass)
		for(auto value : info.hclass->primarySkillInitial)
			initial += value;
	enemyHero.typicalLevel = MCTSEnemyHero::typicalSchoolLevel(1 + std::max(0, skills - initial));

	// every spell the hero cast in this battle is in the battle log, also one whose cast this AI did not hear about
	for(const auto & id : battle->getBattle()->getUsedSpells(enemySide))
		enemyHero.spell(id);
}

void CMCTSBattleAI::battleSpellCast(const BattleID & battleID, const BattleSpellCast * sc)
{
	const BattleSide enemySide = side == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
	// any other cast ends the window in which the effects and the damage seen belong to the enemy hero's last one
	pendingEnemyCast.reset();
	if(side == BattleSide::NONE)
		return;
	// the hero's window shows the mana before and after: the cost of an enemy hero's cast is seen
	const int32_t manaBefore = enemyHero.mana;
	refreshEnemyHero(battleID);
	if(!sc || !sc->castByHero || sc->side != enemySide || enemyHero.side == BattleSide::NONE)
		return;
	auto & known = enemyHero.spell(sc->spellID);
	auto battle = cb->getBattle(battleID);

	// the levels whose cost is the mana the cast took (a spell costs less at higher levels, so they are a range)
	const CSpell * spell = sc->spellID.toSpell();
	if(spell && manaBefore >= 0)
	{
		const int32_t spent = manaBefore - enemyHero.mana;
		int32_t manaReduction = 0;
		int32_t manaIncrease = 0;
		for(const auto * unit : battle->battleGetAllUnits())
		{
			if(unit->unitSide() == enemySide)
				vstd::amax(manaReduction, unit->valOfBonuses(BonusType::CHANGES_SPELL_COST_FOR_ALLY));
			else
				vstd::amax(manaIncrease, unit->valOfBonuses(BonusType::CHANGES_SPELL_COST_FOR_ENEMY));
		}
		int32_t lowest = 4;
		int32_t highest = -1;
		for(int32_t level = known.minLevel; level <= known.maxLevel; ++level)
			if(std::max(0, spell->getCost(level) - manaReduction + manaIncrease) == spent)
			{
				lowest = std::min(lowest, level);
				highest = std::max(highest, level);
			}
		// none fits when something else changed the mana or the cost (an artifact): the cost then shows nothing
		if(highest >= 0)
		{
			known.minLevel = lowest;
			known.maxLevel = highest;
		}
	}

	// a mass spell at some school level: a cast on a whole army shows that level at least, a cast on one unit of
	// several shows a level below it
	const int32_t mass = MCTSEnemyHero::massLevel(sc->spellID);
	if(mass > 0)
	{
		if(sc->affectedCres.size() > 1)
			known.minLevel = std::max(known.minLevel, mass);
		else if(sc->affectedCres.size() == 1)
		{
			const auto * target = battle->battleGetUnitByID(sc->affectedCres.front());
			const auto sideUnits = target ? battle->battleGetUnitsIf([&](const battle::Unit * u) { return u->alive() && !u->isGhost() && u->unitSide() == target->unitSide(); }) : battle::Units();
			if(sideUnits.size() > 1)
				known.maxLevel = std::min(known.maxLevel, mass - 1);
		}
		known.maxLevel = std::max(known.maxLevel, known.minLevel);
	}
	pendingEnemyCast = EnemyCast{sc->spellID, enemyHero.guessFor(known).level, std::vector<uint32_t>(sc->affectedCres.begin(), sc->affectedCres.end()), false};
}

void CMCTSBattleAI::battleStacksEffectsSet(const BattleID & battleID, const SetStackEffect & sse)
{
	if(!pendingEnemyCast)
		return;
	auto & known = enemyHero.spell(pendingEnemyCast->spell);
	for(const auto * list : {&sse.toAdd, &sse.toUpdate})
		for(const auto & [unitId, bonuses] : *list)
			for(const auto & bonus : bonuses)
				if(bonus.source == BonusSource::SPELL_EFFECT && bonus.sid == BonusSourceID(pendingEnemyCast->spell) && bonus.turnsRemain > 0)
					known.duration = std::max<int32_t>(known.duration, bonus.turnsRemain);
}

void CMCTSBattleAI::battleStacksAttacked(const BattleID & battleID, const std::vector<BattleStackAttacked> & bsa, bool)
{
	if(!pendingEnemyCast || pendingEnemyCast->damageSeen || enemyHero.side == BattleSide::NONE)
		return;
	const CSpell * spell = pendingEnemyCast->spell.toSpell();
	if(!spell || !spell->isDamage())
		return;
	auto battle = cb->getBattle(battleID);
	auto & known = enemyHero.spell(pendingEnemyCast->spell);

	// the damage of the guessed level and the visible power, before the hero's own bonuses, on each unit hit
	MCTSAction::GuessedHero plain = enemyHero.guessFor(known);
	plain.level = pendingEnemyCast->level;
	plain.damageScale = 1.0;
	const GuessedHeroCaster caster(battle->sideToPlayer(enemyHero.side), enemyHero.side, nullptr, plain);
	spells::BattleCast cast(battle.get(), &caster, spells::Mode::HERO, spell);
	const auto mechanics = spell->battleMechanics(&cast);

	// the unit the spell hit first takes the full damage (a chain's next ones less): the highest ratio is the hero's;
	// a unit killed took less than the spell's damage, so it only shows a lower bound
	double seen = 0;
	bool exact = false;
	for(const auto & hit : bsa)
	{
		// the damage a spell script deals carries no spell mark: the cast's own units tell it apart
		if(!vstd::contains(pendingEnemyCast->affected, hit.stackAttacked) || (hit.isSpell() && hit.spellID != pendingEnemyCast->spell))
			continue;
		const auto * unit = battle->battleGetUnitByID(hit.stackAttacked);
		if(!unit)
			continue;
		const int64_t expected = mechanics->adjustEffectValue(unit);
		if(expected <= 0)
			continue;
		const double ratio = static_cast<double>(hit.damageAmount) / static_cast<double>(expected);
		if(!hit.killed())
		{
			seen = exact ? std::max(seen, ratio) : ratio;
			exact = true;
		}
		else if(!exact)
			seen = std::max(seen, ratio);
	}
	if(seen <= 0)
		return;
	pendingEnemyCast->damageSeen = true;
	known.damageScale = std::clamp(exact ? seen : std::max(known.damageScale, seen), 0.5, 4.0);
}

void CMCTSBattleAI::actionFinished(const BattleID & battleID, const BattleAction & action)
{
	if(!searchTree || searchTree->battleID != battleID || !cb->getActiveBattles().count(battleID))
		return;
	auto battle = cb->getBattle(battleID);
	SeenAction seen;
	seen.type = action.actionType;
	seen.side = action.side;
	seen.unitId = action.stackNumber;
	seen.spell = action.spell;
	for(const auto & destination : action.target)
	{
		int32_t unitId = destination.unitValue >= 0 ? destination.unitValue : -1;
		if(unitId < 0 && destination.hexValue.isValid())
		{
			// a defender the action killed is still at its hex
			const auto * unit = battle->battleGetUnitByPos(destination.hexValue, true);
			if(!unit)
				unit = battle->battleGetUnitByPos(destination.hexValue, false);
			if(unit)
				unitId = static_cast<int32_t>(unit->unitId());
		}
		seen.aims.emplace_back(unitId, destination.hexValue);
	}
	searchTree->seen.push_back(seen);
}

std::vector<MCTSAction> CMCTSBattleAI::generateActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, DamageCache & cache)
{
	std::vector<MCTSAction> result;
	const auto * attacker = hb->battleGetUnitByID(unit->unitId());

	// a war machine whose hero controls it (the model plays the others by the server's rule): a first aid tent heals
	// a unit of its side, a catapult shoots the walls; a ballista or an arrow tower shoots like any shooter, below
	if(attacker->isFirstAidTent() || attacker->isCatapult())
	{
		if(attacker->isFirstAidTent())
		{
			for(const auto * healed : hb->battleGetUnitsIf([&](const battle::Unit * u) { return u->alive() && u->unitSide() == attacker->unitSide(); }))
			{
				const int64_t lost = static_cast<int64_t>(healed->getMaxHealth()) - healed->getFirstHPleft();
				if(lost <= 0 || !hb->canFirstAid(*attacker, *healed))
					continue;
				MCTSAction heal;
				heal.kind = MCTSAction::Kind::HEAL;
				heal.unitId = attacker->unitId();
				heal.targetId = healed->unitId();
				heal.rolloutValue = static_cast<double>(lost);
				result.push_back(heal);
			}
		}
		else if(!hb->getAttackableWallParts().empty())
		{
			MCTSAction shot;
			shot.kind = MCTSAction::Kind::CATAPULT;
			shot.unitId = attacker->unitId();
			result.push_back(shot);
		}
		MCTSAction defend;
		defend.kind = MCTSAction::Kind::DEFEND;
		defend.unitId = attacker->unitId();
		result.push_back(defend);
		return result;
	}

	PotentialTargets targets(attacker, cache, hb);

	// one attack per enemy: the one with the highest attack value
	std::map<uint32_t, const AttackPossibility *> bestPerEnemy;
	for(const auto & ap : targets.possibleAttacks)
	{
		const uint32_t id = ap.attack.defender->unitId();
		auto it = bestPerEnemy.find(id);
		if(it == bestPerEnemy.end() || ap.attackValue() > it->second->attackValue())
			bestPerEnemy[id] = &ap;
	}

	for(const auto & [id, ap] : bestPerEnemy)
	{
		MCTSAction a;
		a.kind = MCTSAction::Kind::ATTACK;
		a.unitId = attacker->unitId();
		a.targetId = id;
		a.shooting = ap->attack.shooting;
		a.from = ap->from;
		a.defenderPos = ap->attack.defenderPos;
		a.distance = ap->attack.chargeDistance;
		a.rolloutValue = ap->attackValue();
		result.push_back(a);
	}

	// one move towards every enemy that cannot be attacked this turn
	if(!targets.unreachableEnemies.empty())
	{
		auto reachability = hb->getReachability(attacker);
		auto available = hb->battleGetAvailableHexes(reachability, attacker, false);

		std::vector<std::pair<uint32_t, const battle::Unit *>> enemies;
		for(const auto * enemy : targets.unreachableEnemies)
			if(enemy->alive() && enemy->getPosition().isValid())
				enemies.emplace_back(enemy->unitId(), enemy);
		std::ranges::sort(enemies, [](const auto & a, const auto & b) { return a.first < b.first; });

		std::set<BattleHex> used;
		for(const auto & [id, enemy] : enemies)
		{
			BattleHex best = BattleHex::INVALID;
			int bestDistance = std::numeric_limits<int>::max();
			for(const auto & hex : available)
			{
				const int d = BattleHex::getDistance(hex, enemy->getPosition());
				if(d < bestDistance || (d == bestDistance && hex.toInt() < best.toInt()))
				{
					bestDistance = d;
					best = hex;
				}
			}

			if(!best.isValid() || best == attacker->getPosition() || used.count(best))
				continue;

			used.insert(best);
			MCTSAction a;
			a.kind = MCTSAction::Kind::MOVE;
			a.unitId = attacker->unitId();
			a.targetId = id;
			a.from = best;
			a.rolloutValue = -bestDistance;
			result.push_back(a);
		}
	}

	MCTSAction defend;
	defend.kind = MCTSAction::Kind::DEFEND;
	defend.unitId = attacker->unitId();
	result.push_back(defend);

	// the battle window's wait button: once per round, not again in the turn the wait gave the unit
	const auto * unitState = dynamic_cast<const battle::CUnitState *>(attacker);
	if(!attacker->waited() && (!unitState || !unitState->waitedThisRound()))
	{
		MCTSAction wait;
		wait.kind = MCTSAction::Kind::WAIT;
		wait.unitId = attacker->unitId();
		result.push_back(wait);
	}

	return result;
}

namespace
{
/// The spells the hero of `casterSide` can cast now, in a turn of a unit of its side (BattleActionType hero spell: the
/// active unit's side): our hero with every spell of its book, the enemy's with the spells it is known to have, each
/// with the guess of the enemy hero it is cast by. Empty when the hero can't cast now.
std::vector<std::pair<const CSpell *, std::optional<MCTSAction::GuessedHero>>> heroSpellCandidates(HypotheticBattle & hb, BattleSide casterSide, const MCTSEnemyHero * enemyHero)
{
	std::vector<std::pair<const CSpell *, std::optional<MCTSAction::GuessedHero>>> candidates;
	if(const CGHeroInstance * hero = knownHero(hb, casterSide))
	{
		if(hb.battleCanCastSpell(hero, spells::Mode::HERO) != ESpellCastProblem::OK)
			return candidates;
		for(const auto * s : LIBRARY->spellh->getObjects())
			if(s->isCombat() && s->canBeCast(&hb, spells::Mode::HERO, hero))
				candidates.emplace_back(s, std::nullopt);
	}
	else if(enemyHero && enemyHero->side == casterSide && !seesSide(hb, casterSide))
	{
		for(const auto & known : enemyHero->spells)
		{
			const CSpell * s = known.id.toSpell();
			if(!s || !s->isCombat())
				continue;
			const auto guess = enemyHero->guessFor(known);
			const auto caster = sideCaster(hb, casterSide, guess);
			if(caster.get() && s->canBeCast(&hb, spells::Mode::HERO, caster.get()))
				candidates.emplace_back(s, guess);
		}
	}
	return candidates;
}

using SpellAims = std::vector<std::pair<int32_t, BattleHex>>;

/// Every legal target of a cast, as the aims of MCTSAction, in a fixed order: no destination; every unit or corpse;
/// every hex; every hex with an obstacle; for a spell with two destinations (teleport, sacrifice) every legal pair, the
/// first checked on its own as the battle window does. Casts at hexes that touch the same units are listed once (the
/// first such hex), except for spells that place an obstacle (neutral spells), where every hex is a different cast.
std::vector<SpellAims> legalAims(const CBattleInfoCallback & hb, const spells::Mechanics & mechanics)
{
	std::vector<SpellAims> result;
	const auto types = mechanics.getTargetTypes();
	if(types.empty() || types.front() == spells::AimType::NOTHING)
	{
		if(mechanics.canBeCastAt(spells::Target()))
			result.emplace_back();
		return result;
	}

	auto units = hb.battleGetUnitsIf([](const battle::Unit * u) { return !u->isGhost() && u->getPosition().isValid(); });
	std::ranges::sort(units, [](const battle::Unit * a, const battle::Unit * b) { return a->unitId() < b->unitId(); });

	auto candidates = [&](spells::AimType type)
	{
		SpellAims out;
		if(type == spells::AimType::CREATURE)
		{
			for(const auto * u : units)
				out.emplace_back(static_cast<int32_t>(u->unitId()), BattleHex::INVALID);
			return out;
		}
		for(si16 i = 0; i < GameConstants::BFIELD_SIZE; ++i)
		{
			const BattleHex hex(i);
			if(!hex.isAvailable())
				continue;
			if(type == spells::AimType::OBSTACLE && hb.battleGetAllObstaclesOnPos(hex, false).empty())
				continue;
			out.emplace_back(-1, hex);
		}
		return out;
	};

	const bool collapse = types.size() == 1 && !mechanics.isNeutralSpell() && types.front() != spells::AimType::CREATURE;
	std::set<std::vector<int64_t>> touched;

	std::vector<SpellAims> partial(1);
	for(size_t step = 0; step < types.size(); ++step)
	{
		std::vector<SpellAims> next;
		const auto options = candidates(types[step]);
		for(const auto & aims : partial)
		{
			for(const auto & option : options)
			{
				SpellAims extended = aims;
				extended.push_back(option);
				const auto target = aimsTarget(hb, extended);
				if(!target || !mechanics.canBeCastAt(*target))
					continue;
				if(collapse)
				{
					// what the cast touches: the living units on the hexes it reaches, or the obstacles it removes
					std::vector<int64_t> key;
					if(types.front() == spells::AimType::OBSTACLE)
					{
						for(const auto & obstacle : hb.battleGetAllObstaclesOnPos(option.second, false))
							key.push_back(obstacle->uniqueID);
					}
					else
					{
						for(const auto & hex : mechanics.rangeInHexes(option.second))
							if(const auto * u = hb.battleGetUnitByPos(hex, true))
								key.push_back(u->unitId());
					}
					std::ranges::sort(key);
					key.erase(std::unique(key.begin(), key.end()), key.end());
					if(!touched.insert(key).second)
						continue;
				}
				next.push_back(std::move(extended));
			}
		}
		partial = std::move(next);
	}
	return partial;
}

/// The SPELLCASTER spell a unit rolls for its turn (a faerie dragon), as CBattleInfoCallback::getRandomCastedSpell
/// rolls it for the battle window: by the weights of the abilities that have one
SpellID rollWeightedSpell(const battle::Unit & unit, std::mt19937_64 & rng)
{
	std::vector<SpellID> spells;
	std::vector<int> weights;
	// keep the list pointer alive for the loop (see bonusesUntilAfterAttackSequence)
	const auto casterBonuses = unit.getBonusesOfType(BonusType::SPELLCASTER);
	for(const auto & b : *casterBonuses)
	{
		if(b->parameters && b->parameters->toNumber() > 0 && b->subtype.as<SpellID>().hasValue())
		{
			spells.push_back(b->subtype.as<SpellID>());
			weights.push_back(b->parameters->toNumber());
		}
	}
	if(spells.empty())
		return SpellID::NONE;
	std::discrete_distribution<size_t> pick(weights.begin(), weights.end());
	return spells.at(pick(rng));
}

}

std::vector<MCTSAction> CMCTSBattleAI::generateSpellActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, DamageCache & cache, int limit, const MCTSEnemyHero * enemyHero)
{
	std::vector<MCTSAction> result;
	if(limit <= 0 || !unit || hb->battleIsFinished())
		return result;

	const BattleSide casterSide = unit->unitSide();
	const auto candidates = heroSpellCandidates(*hb, casterSide, enemyHero);
	if(candidates.empty())
		return result;

	const BattleSide enemySide = casterSide == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
	const double before = armyValue(*hb, casterSide, cache) - armyValue(*hb, enemySide, cache);

	auto units = hb->battleGetUnitsIf([](const battle::Unit * u) { return u->alive() && !u->isGhost(); });
	std::ranges::sort(units, [](const battle::Unit * a, const battle::Unit * b) { return a->unitId() < b->unitId(); });

	for(const auto & [s, guess] : candidates)
	{
		const auto caster = sideCaster(*hb, casterSide, guess);
		spells::BattleCast temp(hb.get(), caster.get(), spells::Mode::HERO, s);
		const auto mechanics = s->battleMechanics(&temp);
		const auto aimTypes = mechanics->getTargetTypes();
		if(aimTypes.size() > 1)
			continue; // spells with two destinations (teleport, sacrifice) are not tried yet

		// candidate aims, in a fixed order: no destination, every unit, or for a spell on a location every unit's hex
		// (and for a neutral one, like a wall, the hexes around the enemy)
		std::vector<MCTSAction> aims;
		auto addAim = [&](int32_t id, BattleHex hex)
		{
			MCTSAction a;
			a.kind = MCTSAction::Kind::HERO_SPELL;
			a.unitId = unit->unitId();
			a.spell = s->getId();
			a.guessedHero = guess;
			a.aims.emplace_back(id, hex);
			const auto target = spellTarget(*hb, a);
			if(target && mechanics->canBeCastAt(*target))
				aims.push_back(a);
		};
		const auto aim = aimTypes.empty() ? spells::AimType::NOTHING : aimTypes.front();
		if(aim == spells::AimType::NOTHING)
		{
			MCTSAction a;
			a.kind = MCTSAction::Kind::HERO_SPELL;
			a.unitId = unit->unitId();
			a.spell = s->getId();
			a.guessedHero = guess;
			if(mechanics->canBeCastAt(spells::Target()))
				aims.push_back(a);
		}
		else if(aim == spells::AimType::CREATURE)
		{
			for(const auto * u : units)
				addAim(static_cast<int32_t>(u->unitId()), BattleHex::INVALID);
		}
		else if(aim == spells::AimType::LOCATION)
		{
			std::set<BattleHex> tried;
			for(const auto * u : units)
				if(tried.insert(u->getPosition()).second)
					addAim(-1, u->getPosition());
			if(mechanics->isNeutralSpell())
				for(const auto * u : units)
					if(u->unitSide() == enemySide)
						for(const auto & hex : u->getSurroundingHexes())
							if(tried.insert(hex).second)
								addAim(-1, hex);
		}

		// the best aim of this spell by the quick estimate, played with the evaluation cast on a copy of the state
		std::optional<MCTSAction> best;
		for(auto & a : aims)
		{
			auto inner = std::make_shared<HypotheticBattle>(hb->env, hb);
			const auto target = spellTarget(*inner, a);
			std::map<uint32_t, size_t> effectsBefore;
			for(const auto * u : units)
				effectsBefore[u->unitId()] = spellEffects(*u);
			try
			{
				const auto innerCaster = sideCaster(*inner, casterSide, guess);
				spells::BattleCast cast(inner.get(), innerCaster.get(), spells::Mode::HERO, s);
				inner->evaluateCast(cast, *target);
			}
			catch(const std::exception &)
			{
				continue;
			}
			const double gain = armyValue(*inner, casterSide, cache) - armyValue(*inner, enemySide, cache) - before;

			// an effect that pays off later (a blessing on our unit, a slow on theirs) counts a share of the unit's value
			double touched = 0;
			for(const auto * u : units)
			{
				const auto * after = inner->battleGetUnitByID(u->unitId());
				if(!after || !after->alive() || spellEffects(*after) == effectsBefore[u->unitId()])
					continue;
				const double value = cache.getOriginalValue(after) * static_cast<double>(after->getAvailableHealth()) / std::max<uint32_t>(1, after->getMaxHealth());
				const bool ours = after->unitSide() == casterSide;
				if(mechanics->isPositiveSpell())
					touched += ours ? value : -value;
				else if(mechanics->isNegativeSpell())
					touched += ours ? -value : value;
			}
			a.spellScore = gain + 0.25 * touched;
			if(!best || a.spellScore > best->spellScore)
				best = a;
		}
		if(best && best->spellScore > 0)
			result.push_back(*best);
	}

	std::ranges::stable_sort(result, [](const MCTSAction & a, const MCTSAction & b) { return a.spellScore > b.spellScore; });
	if(result.size() > static_cast<size_t>(limit))
		result.resize(limit);
	return result;
}

std::vector<MCTSAction> CMCTSBattleAI::generateAllActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, DamageCache & cache, std::mt19937_64 * rng)
{
	const auto * attacker = hb->battleGetUnitByID(unit->unitId());
	// a berserk unit's action is forced: it attacks the nearest unit or walks towards it; a controlled first aid tent
	// or catapult already has every action of its own in the reduced set (every heal, the wall shot, defend)
	if(attacker->hasBonusOfType(BonusType::ATTACKS_NEAREST_CREATURE) || attacker->isFirstAidTent() || attacker->isCatapult())
		return generateActions(hb, unit, cache);

	std::vector<MCTSAction> result;

	// a shot at every enemy it can shoot, a melee attack on every enemy from every hex it can attack from (the
	// attacked half of a two-hex enemy is the one AttackPossibility finds best from that hex), most valuable first
	PotentialTargets targets(attacker, cache, hb);
	std::vector<const AttackPossibility *> attacks;
	for(const auto & ap : targets.possibleAttacks)
		attacks.push_back(&ap);
	std::ranges::stable_sort(attacks, [](const AttackPossibility * a, const AttackPossibility * b) { return a->attackValue() > b->attackValue(); });
	for(const auto * ap : attacks)
	{
		MCTSAction a;
		a.kind = MCTSAction::Kind::ATTACK;
		a.unitId = attacker->unitId();
		a.targetId = ap->attack.defender->unitId();
		a.shooting = ap->attack.shooting;
		a.from = ap->from;
		a.defenderPos = ap->attack.defenderPos;
		a.distance = ap->attack.chargeDistance;
		a.rolloutValue = ap->attackValue();
		result.push_back(a);
	}

	const auto spells = generateCreatureSpellActions(hb, attacker, rng);
	result.insert(result.end(), spells.begin(), spells.end());

	MCTSAction defend;
	defend.kind = MCTSAction::Kind::DEFEND;
	defend.unitId = attacker->unitId();
	result.push_back(defend);

	const auto * unitState = dynamic_cast<const battle::CUnitState *>(attacker);
	if(!attacker->waited() && (!unitState || !unitState->waitedThisRound()))
	{
		MCTSAction wait;
		wait.kind = MCTSAction::Kind::WAIT;
		wait.unitId = attacker->unitId();
		result.push_back(wait);
	}

	// a move to every hex it can reach, the hexes nearest to an enemy first
	auto enemies = hb->battleGetUnitsIf([attacker](const battle::Unit * u)
	{
		return u->alive() && !u->isGhost() && u->unitSide() != attacker->unitSide() && u->getPosition().isValid();
	});
	std::ranges::sort(enemies, [](const battle::Unit * a, const battle::Unit * b) { return a->unitId() < b->unitId(); });
	auto reachability = hb->getReachability(attacker);
	std::set<BattleHex> hexes;
	for(const auto & hex : hb->battleGetAvailableHexes(reachability, attacker, false))
		if(hex.isValid() && hex != attacker->getPosition())
			hexes.insert(hex);
	std::vector<MCTSAction> moves;
	for(const auto & hex : hexes)
	{
		MCTSAction a;
		a.kind = MCTSAction::Kind::MOVE;
		a.unitId = attacker->unitId();
		a.from = hex;
		int nearest = std::numeric_limits<int>::max();
		for(const auto * enemy : enemies)
		{
			const int d = BattleHex::getDistance(hex, enemy->getPosition());
			if(d < nearest)
			{
				nearest = d;
				a.targetId = enemy->unitId();
			}
		}
		a.rolloutValue = enemies.empty() ? 0 : -nearest;
		moves.push_back(a);
	}
	std::ranges::stable_sort(moves, [](const MCTSAction & a, const MCTSAction & b) { return a.rolloutValue > b.rolloutValue; });
	result.insert(result.end(), moves.begin(), moves.end());
	return result;
}

std::vector<MCTSAction> CMCTSBattleAI::generateCreatureSpellActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, std::mt19937_64 * rng)
{
	std::vector<MCTSAction> result;
	const auto * caster = unit ? hb->battleGetUnitByID(unit->unitId()) : nullptr;
	if(!caster || hb->battleIsFinished() || hb->battleTacticDist() || !caster->alive() || !caster->canCast())
		return result;

	// UnitSpellAction: every SPELLCASTER spell without a weight; of the weighted ones (a faerie dragon) only the one the
	// battle window rolls for the turn
	std::vector<SpellID> spellIds;
	// keep the list pointer alive for the loop (see bonusesUntilAfterAttackSequence)
	const auto casterBonuses = caster->getBonusesOfType(BonusType::SPELLCASTER);
	for(const auto & b : *casterBonuses)
		if(!b->parameters && b->subtype.as<SpellID>().hasValue() && !vstd::contains(spellIds, b->subtype.as<SpellID>()))
			spellIds.push_back(b->subtype.as<SpellID>());
	if(rng)
		if(const SpellID rolled = rollWeightedSpell(*caster, *rng); rolled.hasValue() && !vstd::contains(spellIds, rolled))
			spellIds.push_back(rolled);

	for(const auto & id : spellIds)
	{
		const CSpell * spell = id.toSpell();
		spells::BattleCast temp(hb.get(), caster, spells::Mode::CREATURE_ACTIVE, spell);
		const auto mechanics = spell->battleMechanics(&temp);
		for(auto & aims : legalAims(*hb, *mechanics))
		{
			MCTSAction a;
			a.kind = MCTSAction::Kind::CREATURE_SPELL;
			a.unitId = caster->unitId();
			a.spell = id;
			a.aims = std::move(aims);
			result.push_back(a);
		}
	}

	// randomSpell.lua (a master genie): a unit of its side, not itself, that one of the beneficial spells is of use to
	if(caster->hasBonusOfType(BonusType::RANDOM_SPELLCASTER))
	{
		auto subjects = hb->battleGetUnitsIf([caster](const battle::Unit * u)
		{
			return u->alive() && !u->isGhost() && u->unitId() != caster->unitId() && u->getPosition().isValid();
		});
		std::ranges::sort(subjects, [](const battle::Unit * a, const battle::Unit * b) { return a->unitId() < b->unitId(); });
		for(const auto * subject : subjects)
		{
			if(hb->battleMatchOwner(caster, subject, false) || genieSpells(*hb, caster, subject).empty())
				continue;
			MCTSAction a;
			a.kind = MCTSAction::Kind::CREATURE_SPELL;
			a.unitId = caster->unitId();
			a.randomSpell = true;
			a.aims.emplace_back(static_cast<int32_t>(subject->unitId()), BattleHex::INVALID);
			result.push_back(a);
		}
	}
	return result;
}

std::vector<const CSpell *> CMCTSBattleAI::genieSpells(const CBattleInfoCallback & battle, const battle::Unit * caster, const battle::Unit * subject)
{
	std::vector<const CSpell *> result;
	if(!caster || !subject)
		return result;

	auto hasEnemy = [&](const std::function<bool(const battle::Unit *)> & predicate)
	{
		return !battle.battleGetUnitsIf([&](const battle::Unit * u) { return battle.battleMatchOwner(subject, u, false) && u->isValidTarget(false) && predicate(u); }).empty();
	};
	const BattleSide otherSide = subject->unitSide() == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
	const bool enemyHero = battle.battleHasHero(otherSide);
	auto melee = [](const battle::Unit * u) { return !u->canShoot(); };
	auto shooter = [](const battle::Unit * u) { return u->canShoot(); };

	// the candidates of randomSpell.lua, in its order, with its checks of use
	const std::vector<std::pair<std::string, std::function<bool()>>> candidates = {
		{"shield", [&] { return hasEnemy(melee); }},
		{"airShield", [&] { return hasEnemy(shooter); }},
		{"fireShield", [&] { return hasEnemy(melee); }},
		{"protectAir", [&] { return enemyHero; }},
		{"protectFire", [&] { return enemyHero; }},
		{"protectWater", [&] { return enemyHero; }},
		{"protectEarth", [&] { return enemyHero; }},
		{"antiMagic", [&] { return enemyHero; }},
		{"magicMirror", [&] { return enemyHero; }},
		{"cure", [&] { return subject->getFirstHPleft() < subject->getMaxHealth(); }},
		{"bless", nullptr},
		{"bloodlust", [&] { return !subject->canShoot(); }},
		{"precision", [&] { return subject->canShoot(); }},
		{"stoneSkin", nullptr},
		{"prayer", nullptr},
		{"mirth", nullptr},
		{"fortune", nullptr},
		{"haste", nullptr},
		{"slayer", [&] { return hasEnemy([](const battle::Unit * u) { return u->hasBonusOfType(BonusType::KING); }); }},
		{"counterstrike", nullptr},
	};

	std::set<SpellID> active;
	// keep the list pointer alive for the loop (see bonusesUntilAfterAttackSequence)
	const auto spellEffects = subject->getBonuses(Selector::sourceTypeSel(BonusSource::SPELL_EFFECT));
	for(const auto & b : *spellEffects)
		active.insert(b->sid.as<SpellWithMasteryID>().getSpellID());

	const spells::Target target = {battle::Destination(subject)};
	for(const auto & [name, check] : candidates)
	{
		const CSpell * spell = nullptr;
		for(const auto * s : LIBRARY->spellh->getObjects())
			if(s->getJsonKey() == name || s->getJsonKey() == "core:" + name)
				spell = s;
		if(!spell || active.count(spell->getId()))
			continue;
		const spells::BattleCast cast(&battle, caster, spells::Mode::CREATURE_ACTIVE, spell);
		if(!spell->battleMechanics(&cast)->canBeCastAt(target))
			continue;
		if(check && !check())
			continue;
		result.push_back(spell);
	}
	return result;
}

std::vector<MCTSAction> CMCTSBattleAI::generateAllHeroSpellActions(std::shared_ptr<HypotheticBattle> hb, const battle::Unit * unit, const MCTSEnemyHero * enemyHero)
{
	std::vector<MCTSAction> result;
	if(!unit || hb->battleIsFinished())
		return result;
	const BattleSide casterSide = unit->unitSide();
	for(const auto & [s, guess] : heroSpellCandidates(*hb, casterSide, enemyHero))
	{
		const auto caster = sideCaster(*hb, casterSide, guess);
		spells::BattleCast temp(hb.get(), caster.get(), spells::Mode::HERO, s);
		const auto mechanics = s->battleMechanics(&temp);
		for(auto & aims : legalAims(*hb, *mechanics))
		{
			MCTSAction a;
			a.kind = MCTSAction::Kind::HERO_SPELL;
			a.unitId = unit->unitId();
			a.spell = s->getId();
			a.guessedHero = guess;
			a.aims = std::move(aims);
			result.push_back(a);
		}
	}
	return result;
}

namespace
{

/// The rollout's simple policy for a unit: its most valuable attack when that gains something, else a move towards the
/// nearest enemy it can't attack, else its best attack anyway, else defend (actions of CMCTSBattleAI::generateActions)
const MCTSAction & greedyAction(const std::vector<MCTSAction> & actions)
{
	const MCTSAction * attack = nullptr;
	const MCTSAction * move = nullptr;
	const MCTSAction * defend = nullptr;
	for(const auto & a : actions)
	{
		// a war machine: the tent heals the unit that lost the most, the catapult shoots
		if((a.kind == MCTSAction::Kind::HEAL || a.kind == MCTSAction::Kind::CATAPULT) && (!attack || a.rolloutValue > attack->rolloutValue))
			attack = &a;
		else if(a.kind == MCTSAction::Kind::ATTACK && (!attack || a.rolloutValue > attack->rolloutValue))
			attack = &a;
		else if(a.kind == MCTSAction::Kind::MOVE && (!move || a.rolloutValue > move->rolloutValue))
			move = &a;
		else if(a.kind == MCTSAction::Kind::DEFEND)
			defend = &a;
	}
	if(attack && attack->rolloutValue > 0)
		return *attack;
	if(move)
		return *move;
	if(attack)
		return *attack;
	return defend ? *defend : actions.front();
}

/// Our hero casts the stored spell on the model, with the same random rolls as the server when chance has a generator.
/// Returns false when the cast can't be made in this state (a target died, no mana), and then nothing changes.
bool castHeroSpell(HypotheticBattle & hb, const MCTSAction & action, const MCTSChance & chance)
{
	const auto * unit = hb.battleGetUnitByID(action.unitId);
	const auto caster = sideCaster(hb, unit ? unit->unitSide() : BattleSide::NONE, action.guessedHero);
	const CSpell * spell = action.spell.toSpell();
	if(!caster.get() || !spell || !spell->canBeCast(&hb, spells::Mode::HERO, caster.get()))
		return false;
	const auto target = spellTarget(hb, action);
	if(!target)
		return false;

	spells::BattleCast cast(&hb, caster.get(), spells::Mode::HERO, spell);
	if(!spell->battleMechanics(&cast)->canBeCastAt(*target))
		return false;

	std::optional<ChanceGenerator> generator;
	if(chance.rng)
		generator.emplace(*chance.rng);
	hb.setRandomGenerator(generator ? &*generator : nullptr);
	cast.cast(hb.getServerCallback(), *target);
	hb.setRandomGenerator(nullptr);
	return true;
}

/// The unit casts its stored spell on the model, as BattleActionType::makeStartAction and then UnitSpellAction (or, for a
/// master genie, randomSpell.lua) do on the server: the turn status and the spell cast this turn, the cast at the
/// level the server gives it, the obstacle under the caster. Returns the spell cast, or nullptr when it can't be cast
/// in this state (a target died, the unit can't cast), and then nothing changes.
const CSpell * castCreatureSpell(HypotheticBattle & hb, const MCTSAction & action, const MCTSChance & chance)
{
	const auto * unit = hb.battleGetUnitByID(action.unitId);
	if(!unit || !unit->alive() || !unit->canCast())
		return nullptr;
	auto target = spellTarget(hb, action);
	if(!target)
		return nullptr;

	const CSpell * spell = nullptr;
	int32_t level = 0;
	if(action.randomSpell)
	{
		const auto * subject = target->empty() ? nullptr : target->front().unitValue;
		if(!subject || !subject->alive() || hb.battleMatchOwner(unit, subject, false))
			return nullptr;
		const auto options = CMCTSBattleAI::genieSpells(hb, unit, subject);
		if(options.empty())
			return nullptr;
		// env:rngInt: one of them at random
		spell = options.at(chance.rng ? std::uniform_int_distribution<size_t>(0, options.size() - 1)(*chance.rng) : 0);
		const auto ability = unit->getBonus(Selector::type()(BonusType::RANDOM_SPELLCASTER));
		level = unit->getAbilitySpellLevel(std::max(0, ability ? ability->val : 0), spell);
		// the action aims at the subject's hex
		*target = {battle::Destination(subject->getPosition())};
	}
	else
	{
		spell = action.spell.toSpell();
		if(!spell || !unit->hasBonus(Selector::typeSubtype(BonusType::SPELLCASTER, BonusSubtypeID(action.spell))))
			return nullptr;
		const spells::BattleCast check(&hb, unit, spells::Mode::CREATURE_ACTIVE, spell);
		if(!spell->battleMechanics(&check)->canBeCastAt(*target))
			return nullptr;
		level = unit->getSpellSchoolLevel(spell);
	}

	auto state = hb.getForUpdate(action.unitId);
	if(action.randomSpell || !spell->canCastWithoutSkip())
		state->setTurnStatus(battle::UnitTurnStatus::ACTED);
	state->setCastSpellThisTurn(true);

	spells::BattleCast cast(&hb, hb.battleGetUnitByID(action.unitId), spells::Mode::CREATURE_ACTIVE, spell);
	cast.setSpellLevel(level);
	std::optional<ChanceGenerator> generator;
	if(chance.rng)
		generator.emplace(*chance.rng);
	hb.setRandomGenerator(generator ? &*generator : nullptr);
	cast.cast(hb.getServerCallback(), *target);
	hb.setRandomGenerator(nullptr);
	if(const auto * after = hb.battleGetUnitByID(action.unitId); after && after->alive())
		hb.triggerObstaclesUnder(action.unitId);
	return spell;
}

}

namespace
{

/// One action of a unit, without the turn that follows. Returns true when good morale gives the unit another turn.
void flushPendingDeaths(HypotheticBattle & hb, const MCTSChance & chance)
{
	if(hb.pendingDeaths.empty())
		return;
	std::optional<ChanceGenerator> generator;
	if(chance.rng)
		generator.emplace(*chance.rng);
	hb.setRandomGenerator(generator ? &*generator : nullptr);
	hb.flushPendingDeaths();
	hb.setRandomGenerator(nullptr);
}

bool performAction(std::shared_ptr<HypotheticBattle> hb, const MCTSAction & action, DamageCache & cache, const MCTSChance & chance, bool automatic)
{
	const auto * unit = hb->battleGetUnitByID(action.unitId);

	switch(action.kind)
	{
	case MCTSAction::Kind::ATTACK:
	{
		resolveAttack(*hb, action, cache, chance);
		hb->getForUpdate(action.unitId)->setTurnStatus(battle::UnitTurnStatus::ACTED);
		break;
	}
	case MCTSAction::Kind::MOVE:
		// tile by tile as on the server: quicksand or a mine on the way stops the unit
		hb->moveUnitAlongPath(action.unitId, action.from);
		hb->getForUpdate(action.unitId)->setTurnStatus(battle::UnitTurnStatus::ACTED);
		break;
	case MCTSAction::Kind::DEFEND:
		// defend.lua: +20% defence until the next turn, then the obstacle under the unit triggers
		hb->defendUnit(action.unitId);
		break;
	case MCTSAction::Kind::WAIT:
		// wait.lua: the unit acts again at the end of the round, and the obstacle under it triggers
		hb->getForUpdate(action.unitId)->setTurnStatus(battle::UnitTurnStatus::WAITING);
		hb->triggerObstaclesUnder(action.unitId);
		break;
	case MCTSAction::Kind::HERO_SPELL:
		// not a unit action: applyAction handles the turn after it
		castHeroSpell(*hb, action, chance);
		flushPendingDeaths(*hb, chance);
		hb->updateGateState();
		// BattleFlowProcessor::onActionMade: corpses that leave no remains go now, the caster may keep its turn
		hb->removeGhosts();
		return false;
	case MCTSAction::Kind::HEAL:
	case MCTSAction::Kind::CATAPULT:
	{
		// heal.lua and catapult.lua: the spell of the unit's ability, with the rolls of the model's generator
		std::optional<ChanceGenerator> generator;
		if(chance.rng)
			generator.emplace(*chance.rng);
		hb->setRandomGenerator(generator ? &*generator : nullptr);
		if(action.kind == MCTSAction::Kind::HEAL)
			hb->applyFirstAid(action.unitId, action.automaticTarget ? std::nullopt : std::optional<uint32_t>(action.targetId));
		else
			hb->applyCatapultShot(action.unitId);
		hb->setRandomGenerator(nullptr);
		hb->getForUpdate(action.unitId)->setTurnStatus(battle::UnitTurnStatus::ACTED);
		break;
	}
	case MCTSAction::Kind::CREATURE_SPELL:
	{
		const CSpell * cast = castCreatureSpell(*hb, action, chance);
		if(!cast)
		{
			// the stored cast can't be made in this state of the iteration: the unit's turn passes
			hb->getForUpdate(action.unitId)->setTurnStatus(battle::UnitTurnStatus::ACTED);
			return false;
		}
		// BattleFlowProcessor::onActionMade: after a spell that doesn't skip the turn the unit acts again, with no morale
		if(!action.randomSpell && cast->canCastWithoutSkip() && !hb->battleIsFinished())
		{
			const auto * after = hb->battleGetUnitByID(action.unitId);
			return after && after->alive();
		}
		break;
	}
	case MCTSAction::Kind::NO_CAST:
		throw std::logic_error("NO_CAST is not an action of the battle");
	}

	// BattleActionProcessor::makeBattleAction: the death reactions of the action (a phoenix's rebirth) run at its end
	flushPendingDeaths(*hb, chance);

	// BattleFlowProcessor::onActionMade: the gate follows the units after every action, before the morale roll
	hb->updateGateState();
	hb->removeGhosts();

	// BattleFlowProcessor::onActionMade: after a unit action, good morale gives the same unit another turn
	if(!automatic && chance.luckMorale && chance.rng && action.kind != MCTSAction::Kind::DEFEND && !hb->battleIsFinished())
	{
		auto state = hb->getForUpdate(action.unitId);
		const int morale = state->moraleVal();
		if(!state->hadMorale && !state->defended() && !state->waited() && !state->fear && state->alive() && state->canMove() && morale > 0
			&& chance.rollTable(chance.goodMoraleChance, chance.moraleDice, morale))
		{
			hb->resetActiveUnit();
			hb->nextTurn(action.unitId, BattleUnitTurnReason::MORALE);
			return true;
		}
	}
	return false;
}

}

void CMCTSBattleAI::applyAction(std::shared_ptr<HypotheticBattle> hb, const MCTSAction & action, DamageCache & cache, const MCTSChance & chance)
{
	// the hero's choice not to cast: the same unit acts next, in the same state
	if(action.kind == MCTSAction::Kind::NO_CAST)
		return;
	const BattleSide moverSide = hb->battleGetUnitByID(action.unitId)->unitSide();
	if(action.kind == MCTSAction::Kind::HERO_SPELL)
	{
		performAction(hb, action, cache, chance);
		hb->removeBrokenBindings();
		// BattleFlowProcessor::onActionMade after a hero's spell: the unit whose turn it was keeps it, unless the spell
		// killed it, it can't move (blind, stone, paralysis) or it got berserk, which makes it attack at once
		const auto * active = hb->battleActiveUnit();
		if(hb->battleIsFinished() || !active)
			return;
		if(active->alive() && active->canMove() && !active->hasBonusOfType(BonusType::ATTACKS_NEAREST_CREATURE))
			return;
		if(active->alive() && active->canMove())
		{
			const auto forced = berserkAction(*hb, *active);
			if(forced)
				performAction(hb, *forced, cache, chance, true);
			else
				hb->getForUpdate(active->unitId())->setTurnStatus(battle::UnitTurnStatus::ACTED);
		}
		finishTurn(hb, moverSide, cache, chance);
		return;
	}
	if(!performAction(hb, action, cache, chance))
		finishTurn(hb, moverSide, cache, chance);
	else
		hb->removeBrokenBindings(); // good morale: the same unit acts again
}

double CMCTSBattleAI::stateValue(std::optional<BattleSide> winner, BattleSide ourSide, double ownShare, double enemyShare)
{
	if(winner)
	{
		if(*winner != BattleSide::ATTACKER && *winner != BattleSide::DEFENDER)
			return 0.0; // draw: both armies are gone, scored like a loss
		// units that don't keep the battle going (summoned, clones) don't count for the side that is left
		if(*winner == ourSide)
			enemyShare = 0.0;
		else
			ownShare = 0.0;
	}
	return std::clamp(0.5 + 0.5 * (ownShare - enemyShare), 0.0, 1.0);
}

double CMCTSBattleAI::armyValue(const CBattleInfoCallback & battle, BattleSide armySide, const DamageCache & cache)
{
	double value = 0;
	auto units = battle.battleGetUnitsIf([=](const battle::Unit * u)
	{
		return u->alive() && !u->isGhost() && u->unitSide() == armySide && u->isValidTarget();
	});

	for(const auto * u : units)
		value += cache.getOriginalValue(u) * static_cast<double>(u->getAvailableHealth()) / std::max<uint32_t>(1, u->getMaxHealth());

	return value;
}

battle::Units CMCTSBattleAI::attackedUnits(const CBattleInfoCallback & battle, const battle::Unit * attacker, BattleHex targetHex, bool ranged)
{
	battle::Units result;
	AttackableTiles at;
	if(ranged)
		at = battle.getPotentiallyShootableHexes(attacker, targetHex, BattleHex::INVALID);
	else
	{
		try
		{
			at = battle.getPotentiallyAttackableHexes(attacker, targetHex, BattleHex::INVALID);
		}
		catch(const std::runtime_error &)
		{
			return result;
		}
	}

	// a double wide unit is found through both of its hexes
	const auto addOnce = [&result](const battle::Unit * unit)
	{
		if(!vstd::contains(result, unit))
			result.push_back(unit);
	};
	for(const BattleHex & tile : at.hostileCreaturePositions)
	{
		const auto * unit = battle.battleGetUnitByPos(tile, true);
		if(unit && battle.battleGetOwner(unit) != battle.battleGetOwner(attacker) && !unit->isInvincible())
			addOnce(unit);
	}
	for(const BattleHex & tile : at.friendlyCreaturePositions)
	{
		const auto * unit = battle.battleGetUnitByPos(tile, true);
		if(unit && !unit->isInvincible())
			addOnce(unit);
	}
	return result;
}

std::shared_ptr<HypotheticBattle> CMCTSBattleAI::modelBattle(const BattleID & battleID) const
{
	return std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
}

bool CMCTSBattleAI::modelHeroSpell(std::shared_ptr<HypotheticBattle> hb, const MCTSAction & action)
{
	return castHeroSpell(*hb, action, MCTSChance());
}

void CMCTSBattleAI::modelFinishTurn(std::shared_ptr<HypotheticBattle> hb, BattleSide sideThatMoved)
{
	// no morale or fear rolls, but a berserk unit still attacks the nearest unit, with damage rolled from a fixed seed
	DamageCache cache;
	cache.buildDamageCache(hb, hb->battleGetMySide());
	std::mt19937_64 rng(1);
	MCTSChance chance;
	chance.rng = &rng;
	finishTurn(hb, sideThatMoved, cache, chance);
}

std::vector<MCTSAction> CMCTSBattleAI::currentActions(const BattleID & battleID, const CStack * stack) const
{
	auto hb = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
	DamageCache cache;
	cache.buildDamageCache(hb, side);
	return generateActions(hb, stack, cache);
}

std::vector<MCTSPrediction> CMCTSBattleAI::sampleOutcomes(const BattleID & battleID, const MCTSAction & action, int samples, uint64_t seed) const
{
	std::vector<MCTSPrediction> result;
	auto root = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
	DamageCache cache;
	cache.buildDamageCache(root, side);
	std::mt19937_64 chanceRng;
	MCTSChance chance;
	// the model rolls damage, luck, death blow and morale as the server does
	chance.rng = &chanceRng;
	chance.luckMorale = true;
	chance.loadTables(env->game()->getSettings());
	for(int k = 0; k < samples; ++k)
	{
		chanceRng.seed(seed + k);
		auto hb = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
		applyAction(hb, action, cache, chance);
		result.push_back(snapshot(*hb));
	}
	return result;
}

DamageEstimation CMCTSBattleAI::modelDamageRange(const BattleID & battleID, uint32_t attackerId, uint32_t defenderId, bool ranged) const
{
	auto hb = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
	auto attacker = hb->getForUpdate(attackerId);
	auto defender = hb->getForUpdate(defenderId);
	BattleAttackInfo bai(attacker.get(), defender.get(), 0, ranged);
	return hb->calculateDmgRange(bai);
}

MCTSPrediction CMCTSBattleAI::snapshot(const CBattleInfoCallback & battle)
{
	MCTSPrediction p;
	p.valid = true;
	auto units = battle.battleGetUnitsIf([](const battle::Unit * u) { return !u->isGhost() || !u->alive(); });
	for(const auto * u : units)
		p.units[u->unitId()] = {u->alive() ? u->getCount() : 0, u->alive() ? u->getAvailableHealth() : 0};
	const auto * active = battle.battleActiveUnit();
	p.nextActiveUnit = active ? static_cast<int32_t>(active->unitId()) : -1;
	return p;
}

BattleAction CMCTSBattleAI::toBattleAction(const BattleID & battleID, const CStack * stack, const MCTSAction & action) const
{
	auto battle = cb->getBattle(battleID);
	switch(action.kind)
	{
	case MCTSAction::Kind::ATTACK:
		if(action.shooting)
			return BattleAction::makeRangedAttack(stack, battle->battleGetUnitByID(action.targetId));
		return BattleActionType::makeAutomaticAttack(*battle, *stack, action.defenderPos, action.from);
	case MCTSAction::Kind::MOVE:
		return BattleAction::makeMove(stack, action.from);
	case MCTSAction::Kind::HERO_SPELL:
	case MCTSAction::Kind::CREATURE_SPELL:
	{
		if(action.randomSpell)
			return BattleAction::makeRandomSpell(stack, battle->battleGetUnitByID(action.aims.front().first)->getPosition());
		battle::Target target;
		for(const auto & [id, hex] : action.aims)
		{
			if(id >= 0)
				target.emplace_back(battle->battleGetUnitByID(id));
			else
				target.emplace_back(hex);
		}
		if(action.kind == MCTSAction::Kind::CREATURE_SPELL)
			return BattleAction::makeUnitSpell(stack, target, action.spell);
		return BattleAction::makeHeroSpell(stack->unitSide(), target, action.spell);
	}
	case MCTSAction::Kind::WAIT:
		return BattleAction::makeWait(stack);
	case MCTSAction::Kind::HEAL:
		if(action.automaticTarget)
			return BattleAction::makeHeal(stack);
		return BattleAction::makeHeal(stack, battle->battleGetUnitByID(action.targetId));
	case MCTSAction::Kind::CATAPULT:
		return BattleAction::makeCatapultShot(stack);
	case MCTSAction::Kind::NO_CAST:
		throw std::logic_error("NO_CAST has no battle action");
	default:
		return BattleAction::makeDefend(stack);
	}
}

namespace
{
bool sameCast(const MCTSAction & a, const MCTSAction & b)
{
	return a.kind == b.kind && a.spell == b.spell && a.aims == b.aims && a.guessedHero.has_value() == b.guessedHero.has_value();
}
}

std::vector<MCTSAction> CMCTSBattleAI::treeActionsOf(std::shared_ptr<HypotheticBattle> state, const battle::Unit * unit, DamageCache & cache, std::mt19937_64 * spellRoll, bool heroDecided) const
{
	const MCTSEnemyHero * enemyHeroView = enemyHero.side != BattleSide::NONE ? &enemyHero : nullptr;
	// only our hero gets a node of its own for now: the enemy's casts (those seen in this battle) stay in its units' flat
	// lists, as without the level, until the enemy's node has tests of its own (research/06, step 3)
	if(settings.heroLevel && settings.heroSpells && unit->unitSide() == side)
	{
		// the hero's node: not to cast, or one of the casts the list would have without the level, in the same order
		if(!heroDecided)
		{
			auto casts = generateSpellActions(state, unit, cache, settings.spellCandidates, enemyHeroView);
			if(settings.actionSet == Settings::ActionSet::ALL)
			{
				const auto best = casts;
				for(auto & cast : generateAllHeroSpellActions(state, unit, enemyHeroView))
					if(!std::ranges::any_of(best, [&cast](const MCTSAction & b) { return sameCast(b, cast); }))
						casts.push_back(std::move(cast));
			}
			if(!casts.empty())
			{
				MCTSAction noCast;
				noCast.kind = MCTSAction::Kind::NO_CAST;
				noCast.unitId = unit->unitId();
				casts.insert(casts.begin(), noCast);
				return casts;
			}
		}
		if(settings.actionSet == Settings::ActionSet::REDUCED)
			return generateActions(state, unit, cache);
		return generateAllActions(state, unit, cache, spellRoll);
	}

	if(settings.actionSet == Settings::ActionSet::REDUCED)
	{
		auto actions = generateActions(state, unit, cache);
		if(settings.heroSpells)
		{
			auto spells = generateSpellActions(state, unit, cache, settings.spellCandidates, enemyHeroView);
			actions.insert(actions.end(), spells.begin(), spells.end());
		}
		return actions;
	}

	auto actions = generateAllActions(state, unit, cache, spellRoll);
	if(!settings.heroSpells)
		return actions;

	// the best hero casts by the quick estimate are tried right after the unit's attacks and spells, before defend,
	// wait and the moves; with every action, the hero's other casts come last
	auto best = generateSpellActions(state, unit, cache, settings.spellCandidates, enemyHeroView);
	auto firstPassive = std::ranges::find_if(actions, [](const MCTSAction & a) { return a.kind == MCTSAction::Kind::DEFEND || a.kind == MCTSAction::Kind::WAIT || a.kind == MCTSAction::Kind::MOVE; });
	actions.insert(firstPassive, best.begin(), best.end());
	if(settings.actionSet == Settings::ActionSet::ALL)
	{
		for(auto & cast : generateAllHeroSpellActions(state, unit, enemyHeroView))
			if(!std::ranges::any_of(best, [&cast](const MCTSAction & b) { return sameCast(b, cast); }))
				actions.push_back(std::move(cast));
	}
	return actions;
}

std::vector<MCTSAction> CMCTSBattleAI::treeActionsIn(std::shared_ptr<HypotheticBattle> state, const battle::Unit * unit, bool heroDecided) const
{
	DamageCache cache;
	cache.buildDamageCache(state, side);
	std::mt19937_64 spellRoll(settings.seed);
	return treeActionsOf(state, unit, cache, &spellRoll, heroDecided);
}

std::vector<MCTSAction> CMCTSBattleAI::treeActions(const BattleID & battleID, const CStack * stack, bool heroDecided) const
{
	auto hb = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
	DamageCache cache;
	cache.buildDamageCache(hb, side);
	std::mt19937_64 spellRoll(settings.seed);
	return treeActionsOf(hb, stack, cache, &spellRoll, heroDecided);
}

namespace
{
/// Whether a unit carries an effect of a positive spell, or with `positive` false of a negative one
bool hasSpellEffect(const battle::Unit & u, bool positive)
{
	for(const auto & b : *u.getBonuses(Selector::sourceTypeSel(BonusSource::SPELL_EFFECT)))
	{
		const SpellID id = b->sid.as<SpellWithMasteryID>().getSpellID();
		const CSpell * spell = id.hasValue() ? id.toSpell() : nullptr;
		if(spell && (positive ? spell->isPositive() : spell->isNegative()))
			return true;
	}
	return false;
}
}

std::vector<MCTSActionRank> CMCTSBattleAI::rankActions(const HypotheticBattle & state, const std::vector<MCTSAction> & legal, const DamageCache & cache)
{
	using Kind = MCTSAction::Kind;
	std::vector<MCTSActionRank> ranks(legal.size());
	if(legal.empty())
		return ranks;
	const auto * unit = state.battleGetUnitByID(legal.front().unitId);
	if(!unit)
		throw std::logic_error("rankActions: the acting unit is not in the battle");
	const BattleSide unitSide = unit->unitSide();
	const BattleSide enemySide = unitSide == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;
	// a change of V army value moves the reward by about V / (both armies' value)
	const double scale = std::max(1e-9, armyValue(state, unitSide, cache) + armyValue(state, enemySide, cache));

	auto aimUnit = [&](const MCTSAction & a) -> const battle::Unit *
	{
		return a.aims.empty() || a.aims.front().first < 0 ? nullptr : state.battleGetUnitByID(a.aims.front().first);
	};

	// damage ends blind, paralysis and petrification, so an attack on such a unit is not tried first
	std::map<uint32_t, bool> disabledTargets;
	auto disabled = [&](uint32_t targetId)
	{
		const auto it = disabledTargets.find(targetId);
		if(it != disabledTargets.end())
			return it->second;
		const auto * target = state.battleGetUnitByID(targetId);
		return disabledTargets[targetId] = target && target->hasBonusOfType(BonusType::NOT_ACTIVE);
	};

	// the best attack on each enemy, and for each enemy no attack reaches the move that ends nearest to it
	std::map<uint32_t, size_t> bestAttack;
	std::map<uint32_t, size_t> bestMove;
	for(size_t i = 0; i < legal.size(); ++i)
		if(legal[i].kind == Kind::ATTACK)
		{
			const auto it = bestAttack.find(legal[i].targetId);
			if(it == bestAttack.end() || legal[i].rolloutValue > legal[it->second].rolloutValue)
				bestAttack[legal[i].targetId] = i;
		}
	for(size_t i = 0; i < legal.size(); ++i)
		if(legal[i].kind == Kind::MOVE && !bestAttack.contains(legal[i].targetId))
		{
			const auto it = bestMove.find(legal[i].targetId);
			if(it == bestMove.end() || legal[i].rolloutValue > legal[it->second].rolloutValue)
				bestMove[legal[i].targetId] = i;
		}

	// one cast of every hero spell in the BASE tier: the one the quick estimate scores above 0; else, for what the estimate can't score,
	// Dispel on a unit whose effects hurt our side, a rising spell on a corpse, the most valuable unit, the first cast
	auto castKey = [&](const MCTSAction & a)
	{
		const auto * u = aimUnit(a);
		bool helps = true;
		if(a.spell == SpellID::DISPEL || a.spell == SpellID::DISPEL_HELPFUL_SPELLS)
			helps = u && hasSpellEffect(*u, u->unitSide() != unitSide);
		const bool corpse = u && !u->alive();
		double value = 0;
		if(a.spellScore > 0)
			value = a.spellScore;
		else if(corpse)
			value = static_cast<double>(u->unitType()->getAIValue()) * u->unitBaseAmount();
		else if(u)
			value = cache.getOriginalValue(u) * static_cast<double>(u->getAvailableHealth()) / std::max<uint32_t>(1, u->getMaxHealth());
		return std::make_tuple(a.spellScore > 0, helps, corpse, value);
	};
	std::map<int32_t, size_t> keptCast; // spell -> index in legal
	for(size_t i = 0; i < legal.size(); ++i)
		if(legal[i].kind == Kind::HERO_SPELL)
		{
			const auto it = keptCast.find(legal[i].spell.getNum());
			if(it == keptCast.end() || castKey(legal[i]) > castKey(legal[it->second]))
				keptCast[legal[i].spell.getNum()] = i;
		}

	for(size_t i = 0; i < legal.size(); ++i)
	{
		const MCTSAction & a = legal[i];
		MCTSActionRank & r = ranks[i];
		switch(a.kind)
		{
		case Kind::ATTACK:
			// the best attacks come first in the order, but are not kept: a widening node opens them through k(n)
			if(bestAttack.at(a.targetId) == i)
				r.tier = a.rolloutValue > 0 && !disabled(a.targetId) ? MCTSTier::BEST : MCTSTier::BASE;
			else
				r.tier = MCTSTier::ATTACK;
			break;
		case Kind::HERO_SPELL:
			// not kept: with the hero level, whether the hero casts at all is the choice of NO_CAST in the hero's node
			r.tier = a.spellScore > 0 ? MCTSTier::BEST : keptCast.at(a.spell.getNum()) == i ? MCTSTier::BASE : MCTSTier::SPELL;
			break;
		case Kind::MOVE:
			r.tier = bestMove.contains(a.targetId) && bestMove.at(a.targetId) == i ? MCTSTier::BASE : MCTSTier::MOVE;
			break;
		case Kind::NO_CAST:
			// kept and first in widenOrder: the first descent through the hero's node measures the turn without a cast
			r.alwaysKeep = true;
			r.tier = MCTSTier::BEST;
			break;
		default: // defend, wait, the unit's own spells, heals, catapult shots
			r.alwaysKeep = true;
			r.tier = MCTSTier::BASE;
			break;
		}
	}

	// the prior: a fixed share per group of actions of one kind, shared within the group by a softmax of a score;
	// shares and temperatures are starting values (scores in reward units, moves in hexes)
	struct Group
	{
		double share;
		double temperature;
		std::vector<std::pair<size_t, double>> members; // (index in legal, score)
	};
	// a shooter's moves count away from the enemy, and matter less
	const bool shooter = unit->canShoot();
	Group attacks{0.45, 0.01, {}};
	Group bestCasts{0.25, 0.01, {}};
	Group otherCasts{0.02, 1, {}};
	Group defends{0.06, 1, {}};
	Group waits{0.08, 1, {}};
	Group moves{shooter ? 0.05 : 0.14, 2, {}};
	Group unitSpells{0.10, 1, {}};
	// above the share of every cast together, so that NO_CAST ranks first in its tier
	Group noCast{0.5, 1, {}};
	for(size_t i = 0; i < legal.size(); ++i)
	{
		const MCTSAction & a = legal[i];
		switch(a.kind)
		{
		case Kind::ATTACK:
			// an attack on a disabled unit below every attack on an active one: its value is often the highest
			attacks.members.emplace_back(i, a.rolloutValue / scale - (disabled(a.targetId) ? 1 : 0));
			break;
		case Kind::HERO_SPELL:
			if(a.spellScore > 0)
				bestCasts.members.emplace_back(i, a.spellScore / scale);
			else
				otherCasts.members.emplace_back(i, 0);
			break;
		case Kind::MOVE:
			moves.members.emplace_back(i, shooter ? -a.rolloutValue : a.rolloutValue);
			break;
		case Kind::DEFEND:
			defends.members.emplace_back(i, 0);
			break;
		case Kind::WAIT:
			waits.members.emplace_back(i, 0);
			break;
		case Kind::NO_CAST:
			noCast.members.emplace_back(i, 0);
			break;
		default:
			unitSpells.members.emplace_back(i, 0);
			break;
		}
	}
	const std::array<const Group *, 8> groups{&attacks, &bestCasts, &otherCasts, &defends, &waits, &moves, &unitSpells, &noCast};
	double totalShare = 0;
	for(const auto * g : groups)
		if(!g->members.empty())
			totalShare += g->share;
	for(const auto * g : groups)
	{
		if(g->members.empty())
			continue;
		double top = g->members.front().second;
		for(const auto & member : g->members)
			top = std::max(top, member.second);
		double sum = 0;
		for(const auto & member : g->members)
			sum += std::exp((member.second - top) / g->temperature);
		for(const auto & [index, score] : g->members)
			ranks[index].prior = g->share / totalShare * std::exp((score - top) / g->temperature) / sum;
	}

	// every always-keep action gets at least keptFloor / (their number), so that a prior-led search does not starve the
	// actions no pruning may drop; the mass comes from the other priors in proportion, and a kept prior that this
	// scaling would take below the floor is set to the floor as well
	const double keptFloor = 0.03;
	const auto keptCount = std::ranges::count_if(ranks, [](const MCTSActionRank & r) { return r.alwaysKeep; });
	if(keptCount > 0)
	{
		const double minPrior = keptFloor / static_cast<double>(keptCount);
		std::vector<bool> atFloor(ranks.size(), false);
		while(true)
		{
			double floorMass = 0;
			double freeMass = 0;
			for(size_t i = 0; i < ranks.size(); ++i)
			{
				if(atFloor[i])
					floorMass += minPrior;
				else
					freeMass += ranks[i].prior;
			}
			if(freeMass <= 0)
				throw std::logic_error("rankActions: no prior left besides the floor of the always-keep actions");
			const double factor = (1 - floorMass) / freeMass;
			bool raised = false;
			for(size_t i = 0; i < ranks.size(); ++i)
			{
				if(!atFloor[i] && ranks[i].alwaysKeep && ranks[i].prior * factor < minPrior)
				{
					atFloor[i] = true;
					raised = true;
				}
			}
			if(raised)
				continue;
			for(size_t i = 0; i < ranks.size(); ++i)
				ranks[i].prior = atFloor[i] ? minPrior : ranks[i].prior * factor;
			break;
		}
	}

	std::vector<size_t> order(legal.size());
	std::iota(order.begin(), order.end(), 0);
	std::ranges::stable_sort(order, [&ranks](size_t x, size_t y)
	{
		return ranks[x].tier != ranks[y].tier ? ranks[x].tier < ranks[y].tier : ranks[x].prior > ranks[y].prior;
	});
	for(size_t position = 0; position < order.size(); ++position)
		ranks[order[position]].rank = static_cast<int>(position);
	return ranks;
}

std::vector<size_t> CMCTSBattleAI::widenOrder(const std::vector<MCTSActionRank> & ranks)
{
	std::vector<size_t> byRank(ranks.size());
	std::iota(byRank.begin(), byRank.end(), 0);
	std::ranges::sort(byRank, [&ranks](size_t x, size_t y) { return ranks[x].rank < ranks[y].rank; });

	// (group, turn, tier, rank): group 0 the BEST and BASE tiers by rank, so the best attacks lead and a new node, the
	// enemy's too, is not first judged by its Defend and Wait (always-keep actions are BASE; NO_CAST is BEST and ranks
	// first in its hero's node); group 1 the ATTACK, SPELL and MOVE tiers, which take turns so that the k(n) places a
	// small budget gives are not all second hexes of the same attacks
	std::array<int, 5> passed{}; // actions of each tier already given a turn
	std::vector<std::tuple<int, int, int, int>> key(ranks.size());
	for(const size_t p : byRank)
	{
		const MCTSActionRank & r = ranks[p];
		const auto tier = static_cast<size_t>(r.tier);
		if(r.tier <= MCTSTier::BASE)
			key[p] = {0, 0, 0, r.rank};
		else
			key[p] = {1, passed.at(tier)++, static_cast<int>(tier), r.rank};
	}
	std::ranges::sort(byRank, [&key](size_t x, size_t y) { return key[x] < key[y]; });
	return byRank;
}

int CMCTSBattleAI::widenStep(const std::vector<int> & children, const std::vector<int> & legalIndex, const std::vector<MCTSActionRank> & ranks, int visits, bool atRoot, const Settings & settings, bool heroNode)
{
	if(ranks.size() != legalIndex.size())
		throw std::logic_error("progressive widening needs the rank of every legal action");
	auto tried = [&](size_t p) { return children.at(legalIndex.at(p)) >= 0; };

	// where widenKeep allows it, the always-keep actions (defend, wait, the unit's own spells, heals and catapult shots,
	// and NO_CAST in the hero's node) are open besides the k(n) others and take no place in k; with keepHere each gets its child before UCB1 starts at
	// the node
	const bool keepHere = settings.widenKeep == Settings::WidenKeep::EVERY_NODE || (settings.widenKeep == Settings::WidenKeep::ROOT && atRoot);
	auto besidesK = [&](size_t p) { return keepHere && ranks[p].alwaysKeep; };

	// the tree is open-loop: a child whose action can't be made in this state takes no place in k
	int counted = 0;
	for(size_t p = 0; p < legalIndex.size(); ++p)
		if(tried(p) && !besidesK(p))
			counted++;
	const bool widen = counted < widenLimit(settings, visits, heroNode);

	for(const size_t p : widenOrder(ranks))
		if(!tried(p) && (widen || besidesK(p)))
			return static_cast<int>(p);
	return -1;
}

MCTSAction CMCTSBattleAI::search(const BattleID & battleID, const CStack * stack, DecisionStats & stats)
{
	const auto started = std::chrono::steady_clock::now();
	const BattleSide enemySide = side == BattleSide::ATTACKER ? BattleSide::DEFENDER : BattleSide::ATTACKER;

	auto root = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
	DamageCache cache;
	cache.buildDamageCache(root, side);

	double ownStart = std::max(1e-9, armyValue(*root, side, cache));
	double enemyStart = std::max(1e-9, armyValue(*root, enemySide, cache));

	// the spell a faerie dragon rolls for a turn in the tree: from a generator of this decision, so that a node keeps
	// the roll it was listed with
	const uint64_t decision = decisionCounter++;
	std::mt19937_64 spellRollRng(iterationSeed(settings.seed, decision, 3000000000ULL));
	auto actionsOf = [&](std::shared_ptr<HypotheticBattle> state, const battle::Unit * unit, bool heroDecided)
	{
		auto actions = treeActionsOf(state, unit, cache, &spellRollRng, heroDecided);
		stats.expanded++;
		stats.expandedActions += static_cast<int64_t>(actions.size());
		return actions;
	};

	// go on from the node of the kept tree the actions seen since the last decision lead to, if it is this unit's turn there
	auto rootActions = actionsOf(root, stack, false);
	std::vector<Node> tree;
	if(settings.reuseTree && searchTree && searchTree->battleID == battleID)
	{
		const auto & kept = searchTree->nodes;
		const int top = followSeen(kept, searchTree->seen);
		// a node can hold actions of more than one unit (the tree is open-loop), so it is enough that this unit acted there
		if(top >= 0 && kept[top].actionsKnown
			&& std::any_of(kept[top].actions.begin(), kept[top].actions.end(), [&](const MCTSAction & a) { return a.unitId == stack->unitId(); }))
		{
			tree = subtree(kept, top, rootActions);
			stats.reusedNodeVisits = kept[top].visits;
		}
		if(!tree.empty() && tree[0].visits > 0)
		{
			// the kept rewards are relative to the armies of the decision that started the tree
			ownStart = searchTree->ownStart;
			enemyStart = searchTree->enemyStart;
			stats.reusedVisits = tree[0].visits;
		}
		else
			tree.clear();
	}
	if(tree.empty())
	{
		tree.resize(1);
		tree[0].actions = std::move(rootActions);
		tree[0].actionsKnown = true;
		tree[0].mover = stack->unitSide();
		tree[0].children.assign(tree[0].actions.size(), -1);
		tree[0].actionAvailable.assign(tree[0].actions.size(), 0);
	}
	auto keepTree = [&]()
	{
		if(!settings.reuseTree)
			return;
		if(!searchTree)
			searchTree = std::make_unique<SearchTree>();
		searchTree->battleID = battleID;
		searchTree->nodes = std::move(tree);
		searchTree->ownStart = ownStart;
		searchTree->enemyStart = enemyStart;
		searchTree->seen.clear();
	};
	// with the hero's node at the root, the actions of the unit under NO_CAST: the root's state, so listed once
	const bool heroNode = std::ranges::any_of(tree[0].actions, [](const MCTSAction & a) { return a.kind == MCTSAction::Kind::NO_CAST; });
	std::vector<MCTSAction> rootUnitActions;
	if(heroNode)
		rootUnitActions = actionsOf(root, stack, true);
	stats.heroNode = heroNode;
	stats.unitActions = static_cast<int>(heroNode ? rootUnitActions.size() : tree[0].actions.size());
	// the unit's node under the root's NO_CAST lists the decision's unit actions, so it counts as the root (ranks kept for
	// it, and under VCMI_MCTS_PW_KEEP "root" its always-keep actions open besides k); the unit's node under a root cast is
	// in the state after the cast and widens as any other node below the root
	auto isRootUnitNode = [&](int node) { return heroNode && tree[node].parent == 0 && tree[node].action.kind == MCTSAction::Kind::NO_CAST; };
	for(const auto * list : {&tree[0].actions, &rootUnitActions})
		for(const auto & a : *list)
		{
			switch(a.kind)
			{
			case MCTSAction::Kind::ATTACK:
			case MCTSAction::Kind::CATAPULT:
				stats.attackActions++;
				break;
			case MCTSAction::Kind::MOVE:
				stats.moveActions++;
				break;
			case MCTSAction::Kind::HERO_SPELL:
				stats.heroSpellActions++;
				break;
			case MCTSAction::Kind::CREATURE_SPELL:
			case MCTSAction::Kind::HEAL:
				stats.unitSpellActions++;
				break;
			case MCTSAction::Kind::DEFEND:
			case MCTSAction::Kind::WAIT:
				stats.passiveActions++;
				break;
			case MCTSAction::Kind::NO_CAST:
				break;
			}
		}

	// rollout spells: each side's spells ranked by the quick estimate once, at the start of the decision, as if the
	// side could cast now (the round limit is checked again in the rollout); a cast's target side is kept with it
	const MCTSEnemyHero * enemyHeroView = enemyHero.side != BattleSide::NONE ? &enemyHero : nullptr;
	std::map<BattleSide, std::vector<std::pair<MCTSAction, BattleSide>>> rolloutSpellPlan;
	if(settings.heroSpells && settings.rolloutSpells == Settings::RolloutSpells::PLAN)
	{
		auto planState = std::make_shared<HypotheticBattle>(root->env, root);
		planState->castCountersReset = true;
		planState->castSpellsInModel.clear();
		for(const auto heroSide : {side, enemySide})
		{
			const auto sideUnits = planState->battleGetUnitsIf([heroSide](const battle::Unit * u) { return u->alive() && !u->isGhost() && u->unitSide() == heroSide; });
			if(sideUnits.empty())
				continue;
			for(const auto & a : generateSpellActions(planState, sideUnits.front(), cache, settings.spellCandidates, enemyHeroView))
			{
				BattleSide targetSide = BattleSide::NONE;
				if(!a.aims.empty() && a.aims.front().first >= 0)
					if(const auto * target = planState->battleGetUnitByID(a.aims.front().first))
						targetSide = target->unitSide();
				rolloutSpellPlan[heroSide].emplace_back(a, targetSide);
			}
		}
	}

	// the planned cast of the active unit's side in a rollout state, or nothing
	auto plannedCast = [&](HypotheticBattle & hb, const battle::Unit * active) -> std::optional<MCTSAction>
	{
		const BattleSide heroSide = active->unitSide();
		auto it = rolloutSpellPlan.find(heroSide);
		if(it == rolloutSpellPlan.end() || hb.getCastSpells(heroSide) >= 1)
			return std::nullopt;
		for(const auto & [planned, targetSide] : it->second)
		{
			MCTSAction a = planned;
			a.unitId = active->unitId();
			const auto caster = sideCaster(hb, heroSide, a.guessedHero);
			const CSpell * spell = a.spell.toSpell();
			if(!caster.get() || !spell || !spell->canBeCast(&hb, spells::Mode::HERO, caster.get()))
				continue;
			if(targetSide != BattleSide::NONE)
			{
				const auto * target = hb.battleGetUnitByID(a.aims.front().first);
				if(!target || !target->alive() || target->isGhost())
				{
					// the most valuable living unit of the side the cast was aimed at
					const battle::Unit * best = nullptr;
					double bestValue = -1;
					for(const auto * u : hb.battleGetUnitsIf([targetSide](const battle::Unit * x) { return x->alive() && !x->isGhost() && x->unitSide() == targetSide; }))
					{
						const double value = cache.getOriginalValue(u) * static_cast<double>(u->getAvailableHealth()) / std::max<uint32_t>(1, u->getMaxHealth());
						if(value > bestValue)
						{
							bestValue = value;
							best = u;
						}
					}
					if(!best)
						continue;
					a.aims.front().first = static_cast<int32_t>(best->unitId());
				}
			}
			return a;
		}
		return std::nullopt;
	};
	stats.actions = static_cast<int>(tree[0].actions.size());

	if(tree[0].actions.size() == 1)
	{
		stats.nodes = static_cast<int>(tree.size());
		stats.chosen = tree[0].actions.front().toString();
		const MCTSAction only = tree[0].actions.front();
		keepTree();
		return only;
	}

	auto evaluate = [&](const HypotheticBattle & hb) -> double
	{
		const double own = armyValue(hb, side, cache) / ownStart;
		const double enemy = armyValue(hb, enemySide, cache) / enemyStart;
		return stateValue(hb.battleIsFinished(), side, own, enemy);
	};

	// progressive widening ranks the legal actions of every node it passes; the root's state and actions stay the same
	const bool widening = settings.selection == Settings::Selection::PROGRESSIVE_WIDENING;
	std::vector<MCTSActionRank> rootRanks;
	std::vector<MCTSActionRank> rootUnitRanks;
	if(widening)
	{
		rootRanks = rankActions(*root, tree[0].actions, cache);
		if(heroNode)
			rootUnitRanks = rankActions(*root, rootUnitActions, cache);
	}

	std::mt19937_64 chanceRng;
	MCTSChance chance;
	// the model rolls damage, luck, death blow and morale as the server does
	chance.rng = &chanceRng;
	chance.luckMorale = true;
	chance.loadTables(env->game()->getSettings());

	for(int it = 0; it < settings.iterations; ++it)
	{
		// every iteration replays its path from the root with its own rolls, so node values average over them
		chanceRng.seed(iterationSeed(settings.seed, decision, it));
		const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		if(elapsed > settings.maxMs)
		{
			stats.timedOut = true;
			break;
		}

		auto hb = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
		int node = 0;
		// the last edge of the descent was NO_CAST: the unit acts next in the same state, without its hero's casts
		bool heroDecided = false;

		// selection and expansion: at every node the replayed state says who acts and what that unit may do; the
		// descent follows only children whose action is one of those, and adds a child for an action not seen yet
		while(true)
		{
			if(hb->battleIsFinished())
				break;
			const battle::Unit * active = hb->battleActiveUnit();
			if(!active)
				break;

			// the root state is the real one, so its actions are known, and so are those under its NO_CAST; below them
			// they are asked of the state
			const bool rootUnitNode = isRootUnitNode(node);
			const std::vector<MCTSAction> legal = node == 0 ? tree[0].actions : rootUnitNode ? rootUnitActions : actionsOf(hb, active, heroDecided);
			if(legal.empty())
				break;
			if(!tree[node].actionsKnown)
			{
				tree[node].actionsKnown = true;
				tree[node].mover = active->unitSide();
			}

			std::vector<int> legalIndex; // index in tree[node].actions of each legal action
			legalIndex.reserve(legal.size());
			for(const auto & a : legal)
			{
				Node & n = tree[node];
				int found = -1;
				for(size_t i = 0; i < n.actions.size() && found < 0; ++i)
					if(sameEdge(n.actions[i], a) && std::find(legalIndex.begin(), legalIndex.end(), static_cast<int>(i)) == legalIndex.end())
						found = static_cast<int>(i);
				if(found < 0)
				{
					n.actions.push_back(a);
					n.children.push_back(-1);
					n.actionAvailable.push_back(0);
					found = static_cast<int>(n.actions.size()) - 1;
				}
				legalIndex.push_back(found);
			}

			{
				Node & n = tree[node];
				const auto tried = std::count_if(n.children.begin(), n.children.end(), [](int c) { return c >= 0; });
				const auto triedLegal = std::count_if(legalIndex.begin(), legalIndex.end(), [&](int i) { return n.children[i] >= 0; });
				stats.descentSteps++;
				if(tried > triedLegal)
					stats.skippedSteps++; // a stored action can't be made in this state: the old descent could have made it
				// every action that could be made now was available once more
				for(int i : legalIndex)
				{
					n.actionAvailable[i]++;
					if(n.children[i] >= 0)
						tree[n.children[i]].available++;
				}
			}

			std::vector<MCTSActionRank> innerRanks;
			if(widening && node != 0 && !rootUnitNode)
				innerRanks = rankActions(*hb, legal, cache);
			const auto & ranks = node == 0 ? rootRanks : rootUnitNode ? rootUnitRanks : innerRanks;
			const ChildChoice choice = chooseChild(tree, node, legalIndex, ranks, active->unitSide() == side, node == 0 || rootUnitNode, settings);
			if(choice.legal < 0)
				throw std::logic_error("MCTS: no child to take");
			heroDecided = legal[choice.legal].kind == MCTSAction::Kind::NO_CAST;
			if(choice.expand)
			{
				const MCTSAction action = legal[choice.legal];
				const int depth = tree[node].depth + 1;
				applyAction(hb, action, cache, chance);
				Node child;
				child.parent = node;
				child.action = action;
				child.depth = depth;
				child.available = 1;
				tree.push_back(child);
				const int childIndex = static_cast<int>(tree.size()) - 1;
				tree[node].children[legalIndex[choice.legal]] = childIndex;
				node = childIndex;
				stats.maxDepth = std::max(stats.maxDepth, depth);
				break;
			}

			// the action as this state gives it, so details such as the attack distance fit the state
			applyAction(hb, legal[choice.legal], cache, chance);
			node = tree[node].children[legalIndex[choice.legal]];
		}

		// rollout: both sides play on with the rollout policy for the rest of this round and rolloutRounds full rounds
		const int rolloutEndRound = hb->battleGetRound() + settings.rolloutRounds + 1;
		for(int unitTurns = 0; hb->battleGetRound() < rolloutEndRound && unitTurns < 1000; ++unitTurns) // the cap only guards against a stuck model
		{
			if(hb->battleIsFinished())
				break;
			const battle::Unit * active = hb->battleActiveUnit();
			if(!active)
				break;
			// a hero that may cast in this unit's turn casts its best spell first; the unit keeps its turn after it.
			// After NO_CAST, the unit's turn that starts the rollout goes without
			const bool castNow = !heroDecided;
			heroDecided = false;
			if(castNow && settings.heroSpells && settings.rolloutSpells != Settings::RolloutSpells::OFF)
			{
				std::optional<MCTSAction> cast;
				if(settings.rolloutSpells == Settings::RolloutSpells::PLAN)
					cast = plannedCast(*hb, active);
				else if(const auto casts = generateSpellActions(hb, active, cache, 1, enemyHeroView); !casts.empty())
					cast = casts.front();
				if(cast)
				{
					applyAction(hb, *cast, cache, chance);
					if(hb->battleIsFinished())
						break;
					active = hb->battleActiveUnit();
					if(!active)
						break;
				}
			}
			auto actions = generateActions(hb, active, cache);
			std::uniform_int_distribution<size_t> pick(0, actions.size() - 1);
			std::uniform_real_distribution<double> unit01(0.0, 1.0);
			if(settings.greedyRollouts && (settings.rolloutEpsilon <= 0 || unit01(rng) >= settings.rolloutEpsilon))
				applyAction(hb, greedyAction(actions), cache, chance);
			else
				applyAction(hb, actions[pick(rng)], cache, chance);
		}

		const double reward = evaluate(*hb);

		for(int n = node; n >= 0; n = tree[n].parent)
		{
			tree[n].visits++;
			tree[n].total += reward;
			tree[n].total2 += reward * reward;
		}

		stats.iterations++;
	}

	stats.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	stats.nodes = static_cast<int>(tree.size());
	stats.rootMean = tree[0].total / std::max(1, tree[0].visits);

	// most visited root action; the earliest one wins ties
	int bestIndex = 0;
	int bestVisits = -1;
	for(size_t i = 0; i < tree[0].children.size(); ++i)
	{
		const int child = tree[0].children[i];
		const int visits = child < 0 ? 0 : tree[child].visits;
		if(visits > bestVisits)
		{
			bestVisits = visits;
			bestIndex = static_cast<int>(i);
		}
	}

	stats.rootVisits.reserve(tree[0].children.size());
	for(const int child : tree[0].children)
		stats.rootVisits.push_back(child < 0 ? 0 : tree[child].visits);

	// the hero's most visited cast is sent only when it is clearly better than not casting: many casts with no effect
	// share the visits that NO_CAST has alone, so the most visited may be one of them by chance
	if(heroNode && tree[0].actions[bestIndex].kind == MCTSAction::Kind::HERO_SPELL)
	{
		const auto noCast = std::ranges::find_if(tree[0].actions, [](const MCTSAction & a) { return a.kind == MCTSAction::Kind::NO_CAST; });
		const int noCastNode = tree[0].children[noCast - tree[0].actions.begin()];
		if(noCastNode >= 0 && tree[0].children[bestIndex] >= 0 && !castBeatsNoCast(tree, tree[0].children[bestIndex], noCastNode, settings.heroMargin, settings.heroMinGain))
		{
			bestIndex = static_cast<int>(noCast - tree[0].actions.begin());
			stats.castBelowMargin = true;
		}
	}

	// the action sent, the list it is in, its position there, its node and the visits of that list's actions
	MCTSAction chosen = tree[0].actions[bestIndex];
	const std::vector<MCTSAction> * chosenList = &tree[0].actions;
	size_t chosenIndex = bestIndex;
	int chosenNode = tree[0].children[bestIndex];
	std::vector<int> chosenLevelVisits = stats.rootVisits;
	if(chosen.kind == MCTSAction::Kind::NO_CAST)
	{
		// the unit's most visited action under NO_CAST, of those of the root's state; the earliest one wins ties. With no
		// child under NO_CAST, the action a descent there tries first
		assert(!rootUnitActions.empty() && "the unit's actions always have defend");
		if(rootUnitActions.empty())
		{
			MCTSAction defend;
			defend.kind = MCTSAction::Kind::DEFEND;
			defend.unitId = stack->unitId();
			rootUnitActions.push_back(defend);
			rootUnitRanks.clear();
		}
		stats.chosenUnderNoCast = true;
		std::vector<int> unitNodes(rootUnitActions.size(), -1);
		chosenLevelVisits.assign(rootUnitActions.size(), 0);
		if(chosenNode >= 0)
		{
			const Node & under = tree[chosenNode];
			for(size_t j = 0; j < rootUnitActions.size(); ++j)
				for(size_t i = 0; i < under.actions.size(); ++i)
					if(under.children[i] >= 0 && sameEdge(under.actions[i], rootUnitActions[j]))
					{
						unitNodes[j] = under.children[i];
						chosenLevelVisits[j] = tree[under.children[i]].visits;
						break;
					}
		}
		chosenIndex = widening && !rootUnitRanks.empty() ? widenOrder(rootUnitRanks).front() : 0;
		int unitBest = -1;
		for(size_t j = 0; j < rootUnitActions.size(); ++j)
			if(unitNodes[j] >= 0 && (unitBest < 0 || chosenLevelVisits[j] > chosenLevelVisits[unitBest]))
				unitBest = static_cast<int>(j);
		if(unitBest >= 0)
			chosenIndex = unitBest;
		chosen = rootUnitActions[chosenIndex];
		chosenList = &rootUnitActions;
		chosenNode = unitNodes[chosenIndex];
	}

	stats.chosen = chosen.toString();
	stats.chosenVisits = chosenNode < 0 ? 0 : tree[chosenNode].visits;
	stats.chosenMean = chosenNode < 0 ? 0 : tree[chosenNode].total / std::max(1, tree[chosenNode].visits);
	stats.chosenTotal2 = chosenNode < 0 ? 0 : tree[chosenNode].total2;
	if(!settings.statsFile.empty())
	{
		// under progressive widening the chosen action's position in widenOrder, else the rank rankActions gives it
		const auto & chosenRanks = chosenList == &rootUnitActions ? rootUnitRanks : rootRanks;
		// only the Defend put in when the unit's list under NO_CAST was empty has no ranks
		const bool defendFallback = chosenList == &rootUnitActions && chosenRanks.empty();
		if(widening && !defendFallback)
		{
			if(chosenRanks.size() != chosenList->size())
				throw std::logic_error("MCTS: the chosen list and its ranks differ in size");
			const auto order = widenOrder(chosenRanks);
			const auto position = std::ranges::find(order, chosenIndex);
			if(position == order.end())
				throw std::logic_error("MCTS: the chosen action is not in widenOrder");
			stats.chosenRank = static_cast<int>(position - order.begin());
		}
		else
			stats.chosenRank = rankActions(*root, *chosenList, cache).at(chosenIndex).rank;
	}
	// with no child under NO_CAST the chosen action was not tried, so it ties with nothing
	stats.ties = stats.chosenUnderNoCast && chosenNode < 0 ? 0 : static_cast<int>(std::ranges::count(chosenLevelVisits, stats.chosenVisits));
	stats.chosenLevelVisits = chosenLevelVisits;
	for(int node = 0;;)
	{
		int next = -1;
		for(size_t i = 0; i < tree[node].children.size(); ++i)
		{
			const int child = tree[node].children[i];
			if(child >= 0 && (next < 0 || tree[child].visits > tree[next].visits))
				next = child;
		}
		if(next < 0)
			break;
		stats.principalLine.push_back(tree[next].action);
		stats.principalVisits.push_back(tree[next].visits);
		node = next;
	}
	if(widening)
	{
		stats.widenK = widenLimit(settings, tree[0].visits, heroNode);
		stats.widenTried = static_cast<int>(std::ranges::count_if(tree[0].children, [](int child) { return child >= 0; }));
		stats.widenKept = static_cast<int>(std::ranges::count_if(rootRanks, [](const MCTSActionRank & r) { return r.alwaysKeep; }));
	}

	// prediction of the model for the chosen action, compared with the server by the duel harness
	// (with random damage this is one draw; the duel harness can ask for many draws to compare distributions)
	chanceRng.seed(iterationSeed(settings.seed, decision, 1000000000ULL));
	auto predicted = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
	applyAction(predicted, chosen, cache, chance);
	lastPrediction = snapshot(*predicted);

	if(settings.predictSamples > 0)
	{
		lastBefore = snapshot(*root);
		for(int k = 0; k < settings.predictSamples; ++k)
		{
			chanceRng.seed(iterationSeed(settings.seed, decision, 2000000000ULL + k));
			auto sample = std::make_shared<HypotheticBattle>(env.get(), cb->getBattle(battleID));
			applyAction(sample, chosen, cache, chance);
			lastSamples.push_back(snapshot(*sample));
		}
	}

	keepTree();
	return chosen;
}

void CMCTSBattleAI::writeStats(const BattleID & battleID, const CStack * stack, const DecisionStats & s) const
{
	if(settings.statsFile.empty())
		return;
	std::ofstream out(settings.statsFile, std::ios::app);
	out << settings.label
		<< " round=" << cb->getBattle(battleID)->battleGetRound()
		<< " unit=" << stack->unitId()
		<< " actions=" << s.actions
		<< " iters=" << s.iterations
		<< " ms=" << s.ms
		<< " nodes=" << s.nodes
		<< " maxdepth=" << s.maxDepth
		<< " steps=" << s.descentSteps
		<< " skipped=" << s.skippedSteps
		<< " chosen=\"" << s.chosen << "\""
		<< " visits=" << s.chosenVisits
		<< " mean=" << s.chosenMean
		<< " reused=" << s.reusedVisits
		<< " timeout=" << (s.timedOut ? 1 : 0)
		<< " expanded=" << s.expanded
		<< " branching=" << (s.expanded ? static_cast<double>(s.expandedActions) / s.expanded : 0.0)
		<< " herospells=" << s.heroSpellActions;
	// enough digits for the variance sumsq / visits - mean^2 of a child whose rewards differ little
	const auto precision = out.precision(12);
	out << " sumsq=" << s.chosenTotal2;
	out.precision(precision);
	out << " rank=" << s.chosenRank
		<< " attacks=" << s.attackActions
		<< " moves=" << s.moveActions
		<< " unitspells=" << s.unitSpellActions
		<< " passive=" << s.passiveActions;
	if(settings.selection == Settings::Selection::PROGRESSIVE_WIDENING)
	{
		out << " pwk=" << s.widenK
			<< " pwtried=" << s.widenTried
			<< " pwkeep=" << s.widenKept
			<< " ties=" << s.ties;
	}
	if(settings.heroLevel)
	{
		out << " heronode=" << (s.heroNode ? 1 : 0)
			<< " unitactions=" << s.unitActions
			<< " undernocast=" << (s.chosenUnderNoCast ? 1 : 0)
			<< " castbelowmargin=" << (s.castBelowMargin ? 1 : 0);
	}
	out << "\n";
}

void CMCTSBattleAI::activeStack(const BattleID & battleID, const CStack * stack)
{
	lastPrediction = MCTSPrediction();
	lastBefore = MCTSPrediction();
	lastSamples.clear();
	auto battle = cb->getBattle(battleID);

	// only a war machine whose hero controls it gets here, the server plays the others by itself: the search picks the
	// ballista's or tower's target and the unit the tent heals. The catapult shoots the walls, the spell picks the section
	if(stack->isCatapult())
	{
		cb->battleMakeUnitAction(battleID, battle->getAttackableWallParts().empty() ? BattleAction::makeDefend(stack) : BattleAction::makeCatapultShot(stack));
		return;
	}

	refreshEnemyHero(battleID);
	pendingEnemyCast.reset();

	DecisionStats stats;
	const auto started = std::chrono::steady_clock::now();
	const MCTSAction chosen = search(battleID, stack, stats);
	stats.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	decisions.push_back(stats);
	writeStats(battleID, stack, stats);

	if(chosen.kind == MCTSAction::Kind::HERO_SPELL)
		cb->battleMakeSpellAction(battleID, toBattleAction(battleID, stack, chosen));
	else
		cb->battleMakeUnitAction(battleID, toBattleAction(battleID, stack, chosen));
}
