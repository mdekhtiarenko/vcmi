/*
 * AIDuelTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * Runs one whole battle in-process, without client or graphics, where each side is
 * controlled by a real combat AI, created by name through AIFactory exactly as the game
 * does for the combatEnemyAI / combatAlliedAI / combatNeutralAI settings. Prints a turn-by-turn log.
 *
 * Env vars:
 *   VCMI_DUEL_LEFT / VCMI_DUEL_RIGHT  - "BattleAI" (default left; the model of clean VCMI), "StupidAI" (default right),
 *                                       "MCTSBattleAI" or "BattleAIImprovedModel" (BattleAI on our own battle model, AI/BattleModel)
 *   VCMI_DUEL_SEED                    - battle RNG seed (default 1337)
 *   VCMI_DUEL_MAX_ACTIONS             - actions after which an unfinished battle stops; it then prints DUEL_LIMIT and fails (default 5000);
 *                                       a battle that stops earlier without a result prints DUEL_NO_RESULT and fails
 *   VCMI_DUEL_LOG                     - file to write the log to (default: stdout)
 *   VCMI_DUEL_PREDICT_LOG             - file to append MCTS model-vs-server comparisons to (default: none)
 *   VCMI_DUEL_SPELLS                  - spells both heroes know, comma separated (e.g. "core:slow,core:lightningBolt");
 *                                       default none: no spellbook, no hero spells
 *   VCMI_DUEL_MANA / VCMI_DUEL_POWER / VCMI_DUEL_MASTERY - with spells: mana (default 40), spell power (default 3)
 *                                       and level of all four magic schools, 0-3 (default 1) of both heroes
 *   (MCTSBattleAI also reads VCMI_MCTS_* variables, see AI/MCTSBattleAI/MCTSBattleAI.h)
 *
 * Stage armies (see test/battleAI/duel/README.md; the runner test/battleAI/duel/run.sh sets these):
 *   VCMI_DUEL_STAGE                   - label of the stage; switches the armies from the fixed Castle ones to town growth
 *   VCMI_DUEL_FACTION_L / _R          - faction of each side, e.g. "core:castle"
 *   VCMI_DUEL_LEVELS / _WEEKS         - creature levels taken (1..7) and weeks of growth of a town with Castle and hordes
 *   VCMI_DUEL_UPGRADED                - 1: upgraded creatures, 0: base ones
 *   VCMI_DUEL_BONUS_L / _R            - percent added to every stack of that side (default 0)
 *   VCMI_DUEL_HERO                    - hero whose starting skills both sides get, e.g. "core:lordHaart"
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"

#include "../server/battles/BattleTestFixture.h"

#ifdef ENABLE_MCTS_AI
#include "AI/MCTSBattleAI/MCTSBattleAI.h"
#endif
#include "lib/callback/AIFactory.h"
#include "lib/callback/CBattleGameInterface.h"
#include "lib/battle/BattleAction.h"
#include "lib/GameLibrary.h"
#include "lib/mapObjects/CGHeroInstance.h"
#include "lib/entities/faction/CFaction.h"
#include "lib/entities/faction/CTown.h"
#include "lib/entities/hero/CHero.h"
#include "lib/entities/hero/CHeroClass.h"
#include "lib/CCreatureHandler.h"
#include "lib/modding/IdentifierStorage.h"
#include "lib/modding/ModScope.h"
#include "lib/entities/hero/CHeroHandler.h"
#include "lib/spells/CSpellHandler.h"
#include "lib/bonuses/Bonus.h"
#include "lib/battle/CPlayerBattleCallback.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/networkPacks/PacksForServer.h"
#include "lib/networkPacks/PacksForClientBattle.h"
#include "lib/networkPacks/SetStackEffect.h"
#include "server/CGameHandler.h"
#include "lib/callback/GameRandomizer.h"
#include "lib/gameState/CGameState.h"
#include "server/activities/ActivityProcessor.h"
#include "server/activities/BattleActivities.h"

namespace test
{

/// Keeps the last action an AI submitted instead of sending it over the network
class CapturingClient : public IClient
{
public:
	std::optional<BattleAction> lastAction;

	std::optional<BattleAction> makeSurrenderRetreatDecision(PlayerColor, const BattleID &, const BattleStateInfoForRetreat &) override
	{
		return std::nullopt; // never flee: we want the fight to the end
	}

	int sendRequest(const CPackForServer & request, PlayerColor, bool) override
	{
		if(const auto * ma = dynamic_cast<const MakeAction *>(&request))
			lastAction = ma->ba;
		return 0;
	}
};

static std::string envOr(const char * name, const std::string & fallback)
{
	const char * value = std::getenv(name);
	return value && *value ? std::string(value) : fallback;
}

class AIDuelTest : public BattleTestFixture
{
public:
	struct Side
	{
		std::string aiName;
		std::shared_ptr<CBattleGameInterface> ai;
		std::shared_ptr<CBattleCallback> callback;
		CapturingClient client;
		double totalMs = 0;
		double maxMs = 0;
		int decisions = 0;
	};

	BattleSideArray<Side> sides;
	std::ofstream file;
	std::ostream * out = &std::cout;

	std::shared_ptr<CBattleGameInterface> makeAI(const std::string & name)
	{
		// AIFactory falls back to EmptyAI for unknown names; a duel needs a real AI
		static const std::set<std::string> known = {"BattleAI", "StupidAI", "MMAI", "MCTSBattleAI", "BattleAIImprovedModel"};
		if(!known.count(name))
			throw std::runtime_error("Unknown battle AI: " + name);
		return AIFactory::createBattleAI(name);
	}

	std::string describe(const CStack * s) const
	{
		return s->unitType()->getJsonKey() + "#" + std::to_string(s->unitId()) + (s->unitSide() == BattleSide::ATTACKER ? "(L)" : "(R)");
	}

	std::map<uint32_t, std::string> names;

	static std::string actionText(const BattleAction & a)
	{
		static const std::map<int, std::string> kinds = {{0,"skip"},{2,"retreat"},{3,"surrender"},{4,"hero spell"},{5,"move"},{6,"wait"},{7,"defend"},
			{8,"melee"},{9,"shoot"},{10,"catapult"},{11,"unit spell"},{12,"bad morale"},{13,"heal"},{15,"melee+return"},{16,"long weapon"}};
		const int t = a.actionType.getNum();
		std::string text = kinds.count(t) ? kinds.at(t) : "action " + std::to_string(t);
		if(a.spell.hasValue())
			text += " " + a.spell.toSpell()->getJsonKey();
		std::string targets;
		for(const auto & d : a.target)
			targets += (targets.empty() ? "" : ",") + std::to_string(d.hexValue.toInt());
		return targets.empty() ? text : text + " @" + targets;
	}
	std::map<uint32_t, int> lastCounts;

	bool battleOngoing() const { return !gameState()->currentBattles.empty(); }

	/// Unit counts by id; once the battle is gone the last known counts stay
	std::map<uint32_t, int> snapshot()
	{
		if(!battleOngoing())
			return lastCounts;
		std::map<uint32_t, int> counts;
		for(const auto & s : battle()->stacks)
		{
			counts[s->unitId()] = s->alive() ? s->getCount() : 0;
			if(!names.count(s->unitId()))
				names[s->unitId()] = describe(s.get());
		}
		lastCounts = counts;
		return counts;
	}

	struct StageStack { CreatureID creature; int count; int aiValue; };
	BattleSideArray<std::vector<StageStack>> stageStacks;

	static CreatureID requireId(const std::string & category, const std::string & name)
	{
		const auto id = LIBRARY->identifiers()->getIdentifier(ModScope::scopeGame(), category, name);
		if(!id)
			throw std::runtime_error("unknown " + category + " " + name);
		return CreatureID(*id);
	}

	/// Both heroes get the starting skills of one hero type from the game config
	void applyStageHero(const std::string & name)
	{
		const auto * type = dynamic_cast<const CHero *>(LIBRARY->heroTypes()->getById(HeroTypeID(requireId("hero", name).getNum())));
		if(!type)
			throw std::runtime_error("hero " + name + " is not a plain hero type");
		for(auto * hero : {attackerSideHero, defenderSideHero})
		{
			const auto & primary = type->getHeroClass()->primarySkillInitial;
			for(size_t i = 0; i < primary.size(); ++i)
				hero->setPrimarySkill(PrimarySkill(i), primary[i], ChangeValueMode::ABSOLUTE);
			for(const auto & [skill, level] : type->secSkillsInit)
				hero->setSecSkillLevel(skill, level, ChangeValueMode::ABSOLUTE);
		}
	}

	/// Weekly growth of a fully built town (Castle doubles it, hordes add theirs, no Grail), one stack per creature level
	void stageArmies(const std::string & stage)
	{
		const int levels = std::stoi(envOr("VCMI_DUEL_LEVELS", "7"));
		const int weeks = std::stoi(envOr("VCMI_DUEL_WEEKS", "1"));
		const bool upgraded = envOr("VCMI_DUEL_UPGRADED", "0") == "1";
		for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			const bool left = side == BattleSide::ATTACKER;
			const std::string factionName = envOr(left ? "VCMI_DUEL_FACTION_L" : "VCMI_DUEL_FACTION_R", "core:castle");
			const int bonusPercent = std::stoi(envOr(left ? "VCMI_DUEL_BONUS_L" : "VCMI_DUEL_BONUS_R", "0"));
			const auto factionId = LIBRARY->identifiers()->getIdentifier(ModScope::scopeGame(), "faction", factionName);
			if(!factionId)
				throw std::runtime_error("unknown faction " + factionName);
			const CTown * town = dynamic_cast<const CFaction &>(*FactionID(*factionId).toEntity(LIBRARY)).getTown();
			if(!town || levels < 1 || levels > static_cast<int>(town->creatures.size()))
				throw std::runtime_error("faction " + factionName + " has no town or too few levels");

			std::string text;
			int64_t total = 0;
			for(int level = 0; level < levels; ++level)
			{
				const auto & tier = town->creatures.at(level);
				if(upgraded && tier.size() < 2)
					throw std::runtime_error("no upgraded creature on level " + std::to_string(level + 1));
				const CreatureID id = upgraded ? tier.back() : tier.front();
				const CCreature * creature = id.toCreature();
				int weekly = creature->getGrowth() * 2;
				for(const auto & [index, hordeLevel] : town->hordeLvl)
					if(hordeLevel == level)
						weekly += creature->getHorde();
				const int count = static_cast<int>(std::lround(weekly * weeks * (100 + bonusPercent) / 100.0));
				const int row = levels == 1 ? 5 : static_cast<int>(std::lround(level * 10.0 / (levels - 1)));
				addStack(side, id, BattleHex(left ? 2 : 14, row), count);
				stageStacks[side].push_back({id, count, creature->getAIValue()});
				total += static_cast<int64_t>(count) * creature->getAIValue();
				text += (text.empty() ? "" : ";") + creature->getJsonKey() + ":" + std::to_string(count) + ":" + std::to_string(creature->getAIValue());
			}
			std::cout << "DUEL_ARMY stage=" << stage << " side=" << (left ? "L" : "R") << " faction=" << factionName
				<< " bonus=" << bonusPercent << " ai_total=" << total << " stacks=" << text << std::endl;
		}
	}

	void armies()
	{
		if(const std::string stage = envOr("VCMI_DUEL_STAGE", ""); !stage.empty())
		{
			stageArmies(stage);
			return;
		}
		// mirrored Castle armies, BattleHex(x, y) on the 17x11 field
		struct Slot { const char * creature; int y; int count; };
		const std::vector<Slot> army = {
			{"core:archer", 2, 20},
			{"core:griffin", 5, 8},
			{"core:swordsman", 8, 6},
			{"core:pikeman", 10, 25},
		};
		for(const auto & slot : army)
		{
			addStack(BattleSide::ATTACKER, creatureByName(slot.creature), BattleHex(1, slot.y), slot.count);
			addStack(BattleSide::DEFENDER, creatureByName(slot.creature), BattleHex(15, slot.y), slot.count);
		}
	}
};

TEST_F(AIDuelTest, WholeBattleBetweenTwoAIs)
{
	const int seed = std::stoi(envOr("VCMI_DUEL_SEED", "1337"));
	const int maxActions = std::stoi(envOr("VCMI_DUEL_MAX_ACTIONS", "5000"));
	sides[BattleSide::ATTACKER].aiName = envOr("VCMI_DUEL_LEFT", "BattleAI");
	sides[BattleSide::DEFENDER].aiName = envOr("VCMI_DUEL_RIGHT", "StupidAI");
	const std::string logPath = envOr("VCMI_DUEL_LOG", "");
	const std::string predictPath = envOr("VCMI_DUEL_PREDICT_LOG", "");
	if(!logPath.empty())
	{
		file.open(logPath);
		out = &file;
	}

	startGame();
	gameHandler->randomizer->setSeed(seed);
	if(const std::string hero = envOr("VCMI_DUEL_HERO", ""); !hero.empty())
		applyStageHero(hero);
	startBattle();
	battle()->stacks.clear(); // drop the fixture's token armies
	armies();

	// optional extra luck, morale and death blow chance on every unit, to exercise those rolls in the model
	for(const auto & [envName, type] : std::vector<std::pair<const char *, BonusType>>{
			{"VCMI_DUEL_LUCK", BonusType::LUCK}, {"VCMI_DUEL_MORALE", BonusType::MORALE}, {"VCMI_DUEL_DEATH_BLOW", BonusType::DOUBLE_DAMAGE_CHANCE}})
	{
		const int value = std::stoi(envOr(envName, "0"));
		if(value != 0)
			for(const auto & s : battle()->stacks)
				s->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, type, BonusSource::OTHER, value, BonusSourceID()));
	}

	const std::string spellList = envOr("VCMI_DUEL_SPELLS", "");
	if(!spellList.empty())
	{
		std::vector<std::string> names;
		boost::split(names, spellList, boost::is_any_of(","));
		for(auto * hero : {attackerSideHero, defenderSideHero})
		{
			for(const auto & name : names)
			{
				const CSpell * spell = nullptr;
				for(const auto * s : LIBRARY->spellh->getObjects())
					if(s->getJsonKey() == name)
						spell = s;
				ASSERT_NE(spell, nullptr) << "unknown spell " << name;
				teachSpell(hero, spell->getId());
			}
			setMagicMastery(hero, std::stoi(envOr("VCMI_DUEL_MASTERY", "1")));
			hero->setPrimarySkill(PrimarySkill::SPELL_POWER, std::stoi(envOr("VCMI_DUEL_POWER", "3")), ChangeValueMode::ABSOLUTE);
			hero->mana = std::stoi(envOr("VCMI_DUEL_MANA", "40"));
		}
	}

	*out << "=== VCMI headless AI duel, seed " << seed << ": "
		 << sides[BattleSide::ATTACKER].aiName << " (L) vs " << sides[BattleSide::DEFENDER].aiName << " (R) ===\n";
	for(const auto & s : battle()->stacks)
		*out << "  " << describe(s.get()) << " x" << s->getCount() << " at hex " << s->getPosition().toInt()
			 << " morale " << s->moraleVal() << " luck " << s->luckVal() << "\n";

	for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		auto & sd = sides[side];
		const PlayerColor player = battle()->sideToPlayer(side);
		sd.callback = std::make_shared<CBattleCallback>(player, &sd.client);
		sd.callback->onBattleStarted(battle());
		sd.ai = makeAI(sd.aiName);
		sd.ai->initBattleInterface(gameHandler, sd.callback);
		sd.ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, side, false);
	}

	// the battle events a client passes to its AIs (CAdventureAI): casts, effects, spell damage
	server.afterApply = [&](CPackForClient & pack)
	{
		for(auto & sd : sides)
		{
			if(!sd.ai)
				continue;
			if(auto * p = dynamic_cast<BattleSpellCast *>(&pack))
				sd.ai->battleSpellCast(BattleID(0), p);
			else if(auto * p = dynamic_cast<SetStackEffect *>(&pack))
				sd.ai->battleStacksEffectsSet(BattleID(0), *p);
			else if(auto * p = dynamic_cast<StacksInjured *>(&pack))
				sd.ai->battleStacksAttacked(BattleID(0), p->stacks, false);
		}
	};

	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();
	snapshot();

	const auto started = std::chrono::steady_clock::now();
	int actions = 0;
	int lastRound = -100;
	while(server.battleResults.empty() && battleOngoing() && actions < maxActions)
	{
		const auto * active = dynamic_cast<const CStack *>(battle()->battleActiveUnit());
		ASSERT_NE(active, nullptr);

		if(battle()->getRound() != lastRound)
		{
			lastRound = battle()->getRound();
			*out << "--- round " << lastRound << " ---\n";
		}

		const BattleSide side = battle()->playerToSide(battle()->battleGetOwner(active));
		auto & sd = sides[side];
		sd.client.lastAction.reset();
		const auto decisionStart = std::chrono::steady_clock::now();
		sd.ai->activeStack(BattleID(0), active);
		const double decisionMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - decisionStart).count();
		sd.totalMs += decisionMs;
		sd.maxMs = std::max(sd.maxMs, decisionMs);
		sd.decisions++;
		ASSERT_TRUE(sd.client.lastAction.has_value()) << sd.aiName << " made no decision";

		const BattleAction action = *sd.client.lastAction;
		const auto before = snapshot();
		const std::string who = describe(active) + " x" + std::to_string(active->getCount());

		std::string rangeCheck;
#ifdef ENABLE_MCTS_AI
		// VCMI_DUEL_CHECK_RANGE=1: damage range of the attack on the server and in the search model, before the action
		if(auto * mcts = dynamic_cast<CMCTSBattleAI *>(sd.ai.get()); mcts && envOr("VCMI_DUEL_CHECK_RANGE", "0") == "1"
			&& (action.actionType == BattleActionID::MELEE_ATTACK || action.actionType == BattleActionID::RANGED_ATTACK))
		{
			const battle::Unit * target = nullptr;
			for(const auto & dest : action.getTarget(battle()))
			{
				const auto * u = dest.unitValue ? dest.unitValue : battle()->battleGetUnitByPos(dest.hexValue, true);
				if(u && u->unitSide() != active->unitSide())
					target = u;
			}
			if(target)
			{
				const bool ranged = action.actionType == BattleActionID::RANGED_ATTACK;
				BattleAttackInfo bai(active, target, 0, ranged);
				const auto server = battle()->calculateDmgRange(bai);
				const auto model = mcts->modelDamageRange(BattleID(0), active->unitId(), target->unitId(), ranged);
				rangeCheck = " range_server=" + std::to_string(server.damage.min) + "-" + std::to_string(server.damage.max)
					+ " range_model=" + std::to_string(model.damage.min) + "-" + std::to_string(model.damage.max)
					+ " range_match=" + std::to_string(server.damage.min == model.damage.min && server.damage.max == model.damage.max ? 1 : 0);
			}
		}
#endif
		const bool accepted = act(action);
		if(!accepted)
			std::cout << "DUEL_REJECTED seed=" << seed << " ai=" << sd.aiName << " action=" << action.toString() << std::endl;
		ASSERT_TRUE(accepted) << "server rejected " << action.toString();
		++actions;

		// compare what the MCTS model predicted for this action with what the server did
#ifdef ENABLE_MCTS_AI
		if(auto * mcts = dynamic_cast<CMCTSBattleAI *>(sd.ai.get()); mcts && mcts->lastPrediction.valid && !predictPath.empty() && battleOngoing())
		{
			const auto real = CMCTSBattleAI::snapshot(*sd.callback->getBattle(BattleID(0)));
			int countDiff = 0;
			int healthDiff = 0;
			std::string details;
			for(const auto & [id, predicted] : mcts->lastPrediction.units)
			{
				if(!real.units.count(id))
					continue;
				const auto & actual = real.units.at(id);
				if(predicted.first != actual.first)
					countDiff++;
				if(predicted.second != actual.second)
				{
					healthDiff++;
					details += " " + std::to_string(id) + ":pred=" + std::to_string(predicted.first) + "/" + std::to_string(predicted.second)
						+ ",real=" + std::to_string(actual.first) + "/" + std::to_string(actual.second);
				}
			}
			std::ofstream predict(predictPath, std::ios::app);
			predict << "seed=" << seed << " action=" << actions << " ai_side=" << (side == BattleSide::ATTACKER ? "L" : "R")
				<< " units_count_diff=" << countDiff << " units_health_diff=" << healthDiff
				<< " next_pred=" << mcts->lastPrediction.nextActiveUnit << " next_real=" << real.nextActiveUnit
				<< " next_match=" << (mcts->lastPrediction.nextActiveUnit == real.nextActiveUnit ? 1 : 0) << rangeCheck << details;

			// distribution of the model's outcomes against the one outcome of the server, per unit whose health changed
			if(!mcts->lastSamples.empty())
			{
				const auto & samples = mcts->lastSamples;
				int nextHits = 0;
				for(const auto & smp : samples)
					nextHits += smp.nextActiveUnit == real.nextActiveUnit ? 1 : 0;
				predict << " samples=" << samples.size() << " next_p=" << static_cast<double>(nextHits) / samples.size();
				std::map<uint32_t, int> nextDist;
				for(const auto & smp : samples)
					nextDist[smp.nextActiveUnit]++;
				predict << " actor=" << active->unitId() << " next_dist=";
				for(const auto & [id, n] : nextDist)
					predict << id << ":" << n << ";";
				for(const auto & [id, before] : mcts->lastBefore.units)
				{
					if(!real.units.count(id))
						continue;
					const int64_t actual = real.units.at(id).second;
					bool changed = actual != before.second;
					int64_t lo = std::numeric_limits<int64_t>::max();
					int64_t hi = std::numeric_limits<int64_t>::min();
					double sum = 0;
					int below = 0;
					int equal = 0;
					for(const auto & smp : samples)
					{
						const int64_t h = smp.units.count(id) ? smp.units.at(id).second : 0;
						changed = changed || h != before.second;
						lo = std::min(lo, h);
						hi = std::max(hi, h);
						sum += static_cast<double>(h);
						below += h < actual ? 1 : 0;
						equal += h == actual ? 1 : 0;
					}
					if(changed)
						predict << " d" << id << ":before=" << before.second << ",real=" << actual << ",lo=" << lo << ",hi=" << hi
							<< ",mean=" << sum / samples.size() << ",below=" << below << ",eq=" << equal;
				}
			}
			predict << "\n";
		}
#endif

		if(battleOngoing())
			for(auto & s : sides)
				s.ai->actionFinished(BattleID(0), action);

		*out << "  [" << sd.aiName << "] " << who << " -> " << actionText(action);
		for(const auto & [id, count] : snapshot())
			if(before.count(id) && before.at(id) != count)
				*out << " | " << names.at(id) << " " << before.at(id) << "->" << count;
		// the last blow ends the battle before the state is re-read, so derive the kill from the result

		*out << "\n";
	}

	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
	if(server.battleResults.empty() && actions >= maxActions)
	{
		std::cout << "DUEL_LIMIT seed=" << seed << " L=" << sides[BattleSide::ATTACKER].aiName << " R=" << sides[BattleSide::DEFENDER].aiName
			<< " limit=actions max_actions=" << maxActions << " rounds=" << lastRound << " actions=" << actions << " ms=" << ms;
		for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		{
			const auto & sd = sides[side];
			const char * tag = side == BattleSide::ATTACKER ? "L" : "R";
			std::cout << " " << tag << "_avg_ms=" << (sd.decisions ? sd.totalMs / sd.decisions : 0) << " " << tag << "_max_ms=" << sd.maxMs;
		}
		std::cout << std::endl;
	}
	if(server.battleResults.empty() && actions < maxActions)
		std::cout << "DUEL_NO_RESULT seed=" << seed << " actions=" << actions << " rounds=" << lastRound << " ms=" << ms << std::endl;
	ASSERT_FALSE(server.battleResults.empty()) << (actions >= maxActions
		? "battle did not finish in " + std::to_string(maxActions) + " actions"
		: "battle ended without a result after " + std::to_string(actions) + " actions");
	const auto & result = server.battleResults.front();
	std::cout << "DUEL_RESULT seed=" << seed << " L=" << sides[BattleSide::ATTACKER].aiName << " R=" << sides[BattleSide::DEFENDER].aiName
		<< " winner=" << (result.winner == BattleSide::ATTACKER ? "L" : result.winner == BattleSide::DEFENDER ? "R" : "draw")
		<< " rounds=" << lastRound << " actions=" << actions << " ms=" << ms;
	for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		const auto & sd = sides[side];
		const char * tag = side == BattleSide::ATTACKER ? "L" : "R";
		std::cout << " " << tag << "_avg_ms=" << (sd.decisions ? sd.totalMs / sd.decisions : 0) << " " << tag << "_max_ms=" << sd.maxMs;
	}
	// stage armies: aiValue of each army at the start and what is left of it (units not counted as casualties)
	for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
	{
		if(stageStacks[side].empty())
			continue;
		int64_t start = 0;
		int64_t kept = 0;
		for(const auto & stack : stageStacks[side])
		{
			int casualties = 0;
			for(const auto & [id, dead] : result.casualties[side])
				if(id == stack.creature)
					casualties += dead;
			start += static_cast<int64_t>(stack.count) * stack.aiValue;
			kept += static_cast<int64_t>(std::max(0, stack.count - casualties)) * stack.aiValue;
		}
		const char * tag = side == BattleSide::ATTACKER ? "L" : "R";
		std::cout << " " << tag << "_ai_start=" << start << " " << tag << "_ai_kept=" << kept;
	}
	std::cout << std::endl;
	*out << "=== result: winner " << (result.winner == BattleSide::ATTACKER ? "L " + sides[BattleSide::ATTACKER].aiName : "R " + sides[BattleSide::DEFENDER].aiName)
		 << ", last round " << lastRound << ", actions " << actions << ", " << ms << " ms ===\n";
	for(const auto & [id, count] : lastCounts)
		*out << "  " << names.at(id) << " left (before last blow) " << count << "\n";
	for(auto side : {BattleSide::ATTACKER, BattleSide::DEFENDER})
		for(const auto & [id, casualties] : result.casualties[side])
			*out << "  casualties " << (side == BattleSide::ATTACKER ? "L" : "R") << ": " << id.toCreature()->getJsonKey() << " x" << casualties << "\n";
	out->flush();
}


#ifdef ENABLE_MCTS_AI
/// Same attack from the same position many times on the server and in the search model: compares the distributions
/// of the defender's and the attacker's health loss. Trials: VCMI_OUTCOME_TRIALS (default 400).
class ModelOutcomeTest : public AIDuelTest
{
public:
	struct Case
	{
		std::string name;
		const char * attacker;
		int attackerCount;
		const char * defender;
		int defenderCount;
		bool ranged;
		int luck = 0;
		int deathBlow = 0;
	};

	static double ksUniform(std::vector<double> xs)
	{
		std::sort(xs.begin(), xs.end());
		double d = 0;
		const double n = static_cast<double>(xs.size());
		for(size_t i = 0; i < xs.size(); ++i)
			d = std::max({d, (i + 1) / n - xs[i], xs[i] - i / n});
		return d;
	}

	void runCase(const Case & c, int trials)
	{
		std::mt19937_64 pitRng(7);
		std::vector<int64_t> serverDefs, serverAtts, modelDefs, modelAtts;
		double serverDef = 0, modelDef = 0, serverAtt = 0, modelAtt = 0, serverDefSq = 0;
		int modelN = 0;
		constexpr int samplesPerTrial = 20;
		auto * mcts = dynamic_cast<CMCTSBattleAI *>(sides[BattleSide::ATTACKER].ai.get());
		ASSERT_NE(mcts, nullptr);

		for(int trial = 0; trial < trials; ++trial)
		{
			battle()->stacks.clear();
			const BattleHex attackerHex = c.ranged ? BattleHex(1, 2) : BattleHex(7, 5);
			const BattleHex defenderHex = c.ranged ? BattleHex(15, 2) : BattleHex(8, 5);
			CStack * att = addStack(BattleSide::ATTACKER, creatureByName(c.attacker), attackerHex, c.attackerCount);
			CStack * def = addStack(BattleSide::DEFENDER, creatureByName(c.defender), defenderHex, c.defenderCount);
			// reserves far away, so that neither side is wiped out
			addStack(BattleSide::ATTACKER, creatureByName("core:pikeman"), BattleHex(1, 10), 5);
			addStack(BattleSide::DEFENDER, creatureByName("core:pikeman"), BattleHex(15, 10), 5);
			for(CStack * st : {att, def})
			{
				if(c.luck)
					st->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::LUCK, BonusSource::OTHER, c.luck, BonusSourceID()));
				if(c.deathBlow)
					st->addNewBonus(std::make_shared<Bonus>(BonusDuration::PERMANENT, BonusType::DOUBLE_DAMAGE_CHANCE, BonusSource::OTHER, c.deathBlow, BonusSourceID()));
			}
			battle()->activeStack = att->unitId();

			const auto actions = mcts->currentActions(BattleID(0), att);
			const MCTSAction * chosen = nullptr;
			for(const auto & a : actions)
				if(a.kind == MCTSAction::Kind::ATTACK && a.targetId == def->unitId() && a.shooting == c.ranged)
					chosen = &a;
			if(!chosen)
				for(const auto & a : actions)
					std::cout << "  available: " << a.toString() << " from=" << a.from.toInt() << " attacker at " << attackerHex.toInt() << std::endl;
			ASSERT_NE(chosen, nullptr) << c.name << ": the model has no such attack";

			const int64_t defBefore = def->getAvailableHealth();
			const int64_t attBefore = att->getAvailableHealth();
			const auto samples = mcts->sampleOutcomes(BattleID(0), *chosen, samplesPerTrial, 1000003ULL * trial);
			const BattleAction serverAction = mcts->toBattleAction(BattleID(0), att, *chosen);
			ASSERT_TRUE(act(serverAction)) << c.name << ": server rejected " << serverAction.toString();

			const int64_t defLoss = defBefore - (def->alive() ? def->getAvailableHealth() : 0);
			const int64_t attLoss = attBefore - (att->alive() ? att->getAvailableHealth() : 0);
			serverDef += defLoss;
			serverDefSq += static_cast<double>(defLoss) * defLoss;
			serverAtt += attLoss;
			serverDefs.push_back(defLoss);
			serverAtts.push_back(attLoss);
			for(const auto & smp : samples)
			{
				const int64_t d = defBefore - smp.units.at(def->unitId()).second;
				const int64_t a = attBefore - smp.units.at(att->unitId()).second;
				modelDef += d;
				modelAtt += a;
				++modelN;
				modelDefs.push_back(d);
				modelAtts.push_back(a);
			}
		}

		// every trial starts from the same state, so all model draws form one distribution;
		// randomized PIT of each server value under it is uniform when the two distributions agree
		auto pits = [&](const std::vector<int64_t> & server, std::vector<int64_t> model)
		{
			std::sort(model.begin(), model.end());
			std::uniform_real_distribution<double> u(0, 1);
			std::vector<double> result;
			for(int64_t v : server)
			{
				const auto lo = std::lower_bound(model.begin(), model.end(), v) - model.begin();
				const auto hi = std::upper_bound(model.begin(), model.end(), v) - model.begin();
				result.push_back((lo + u(pitRng) * (hi - lo)) / model.size());
			}
			return result;
		};
		const auto pitDef = pits(serverDefs, modelDefs);
		const auto pitAtt = pits(serverAtts, modelAtts);

		const double n = trials;
		const double sMean = serverDef / n;
		const double se = std::sqrt(std::max(0.0, serverDefSq / n - sMean * sMean) / n);
		std::cout << "OUTCOME case=" << c.name << " trials=" << trials
			<< " def_loss server=" << sMean << " model=" << modelDef / modelN << " se=" << se
			<< " att_loss server=" << serverAtt / n << " model=" << modelAtt / modelN
			<< " pit_ks_def=" << ksUniform(pitDef) << " pit_ks_att=" << ksUniform(pitAtt)
			<< " crit=" << 1.36 / std::sqrt(n) << std::endl;
	}
};

TEST_F(ModelOutcomeTest, SameAttackOnServerAndInModel)
{
	const int trials = std::stoi(envOr("VCMI_OUTCOME_TRIALS", "400"));
	sides[BattleSide::ATTACKER].aiName = "MCTSBattleAI";
	startGame();
	gameHandler->randomizer->setSeed(std::stoi(envOr("VCMI_DUEL_SEED", "1")));
	startBattle();
	battle()->stacks.clear();
	armies();

	auto & sd = sides[BattleSide::ATTACKER];
	sd.callback = std::make_shared<CBattleCallback>(battle()->sideToPlayer(BattleSide::ATTACKER), &sd.client);
	sd.callback->onBattleStarted(battle());
	sd.ai = makeAI(sd.aiName);
	sd.ai->initBattleInterface(gameHandler, sd.callback);
	sd.ai->battleStart(BattleID(0), attackerSideHero, defenderSideHero, int3(4, 4, 0), attackerSideHero, defenderSideHero, BattleSide::ATTACKER, false);
	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();

	const std::vector<Case> cases = {
		{"archer20_shoots_pikeman", "core:archer", 20, "core:pikeman", 200, true},
		{"archer7_shoots_pikeman", "core:archer", 7, "core:pikeman", 200, true},
		{"swordsman6_hits_pikeman25", "core:swordsman", 6, "core:pikeman", 25, false},
		{"pikeman30_hits_griffin8", "core:pikeman", 30, "core:griffin", 8, false},
		{"griffin8_hits_swordsman20", "core:griffin", 8, "core:swordsman", 20, false},
		{"archer20_luck2", "core:archer", 20, "core:pikeman", 200, true, 2},
		{"swordsman6_luck3", "core:swordsman", 6, "core:pikeman", 25, false, 3},
		{"pikeman30_deathblow30", "core:pikeman", 30, "core:griffin", 8, false, 0, 30},
	};
	for(const auto & c : cases)
		runCase(c, trials);
}
#endif

}
