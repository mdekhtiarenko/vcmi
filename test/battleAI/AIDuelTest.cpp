/*
 * AIDuelTest.cpp, part of VCMI engine (local experiment, not for upstream)
 *
 * Runs one whole battle in-process, without client or graphics, where each side is
 * controlled by a real combat AI, created by name through AIFactory exactly as the game
 * does for the combatEnemyAI / combatAlliedAI / combatNeutralAI settings. Prints a turn-by-turn log.
 *
 * Env vars:
 *   VCMI_DUEL_LEFT / VCMI_DUEL_RIGHT  - "BattleAI" (default left), "StupidAI" (default right) or "MCTSBattleAI"
 *   VCMI_DUEL_SEED                    - battle RNG seed (default 1337)
 *   VCMI_DUEL_LOG                     - file to write the log to (default: stdout)
 *   VCMI_DUEL_PREDICT_LOG             - file to append MCTS model-vs-server comparisons to (default: none)
 *   (MCTSBattleAI also reads VCMI_MCTS_* variables, see AI/MCTSBattleAI/MCTSBattleAI.h)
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
#include "lib/bonuses/Bonus.h"
#include "lib/battle/CPlayerBattleCallback.h"
#include "lib/callback/CBattleCallback.h"
#include "lib/callback/IClient.h"
#include "lib/networkPacks/PacksForServer.h"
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
		static const std::set<std::string> known = {"BattleAI", "StupidAI", "MMAI", "MCTSBattleAI"};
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

	void armies()
	{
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

	gameHandler->activities->addActivity(std::make_shared<BattleActivity>(gameHandler.get(), battle()));
	beginCombat();
	snapshot();

	const auto started = std::chrono::steady_clock::now();
	int actions = 0;
	int lastRound = -100;
	while(server.battleResults.empty() && battleOngoing() && actions < 1000)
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
				<< " next_match=" << (mcts->lastPrediction.nextActiveUnit == real.nextActiveUnit ? 1 : 0) << details;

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
	ASSERT_FALSE(server.battleResults.empty()) << "battle did not finish in 1000 actions";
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

}
