/*
 * MCTSProfile.h, part of VCMI engine (coursework experiment, not for upstream)
 *
 * Where the time of one MCTS decision goes. Off by default; VCMI_MCTS_PROFILE=1 (or 2, which also times the bonus
 * lists of model units) turns it on, and then the search
 * wraps its phases in MCTSProfile::Scope and logs one line per decision (logAi, info level), also written to the
 * stats file. The phases do not overlap and add up to the decision's time. The counters of HypotheticBattle (unit
 * states copied into a model, bonus lists a model unit assembles) are taken inside the phases and reported apart.
 *
 * License: GNU General Public License v2.0 or later
 */
#pragma once

#include <array>
#include <chrono>
#include <string>

struct MCTSProfile
{
	using Clock = std::chrono::steady_clock;

	enum Phase : uint8_t
	{
		SETUP, // root state, damage cache, root actions, rollout spell plan
		TREE_REUSE, // keeping the subtree of the previous decision (when the search reuses its tree)
		STATE_COPY, // a fresh model of the real battle for an iteration
		TREE_SELECT, // UCB choice of a child
		TREE_EXPAND, // actions of a new node
		TREE_REPLAY, // actions of the path from the root applied to the model
		ROLLOUT_SPELL, // choice of a hero's cast in a rollout
		ROLLOUT_ACTIONS, // actions of the unit in a rollout, with the value of every attack
		ROLLOUT_PICK, // greedy or random pick among them
		ROLLOUT_APPLY, // the picked action (and the cast) applied to the model
		EVALUATE,
		BACKPROP,
		FINISH, // choice of the root action and the prediction for the duel harness
		COUNT
	};

	std::array<int64_t, COUNT> ns{};
	std::array<int64_t, COUNT> calls{};

	int64_t wallNs = 0; // the whole decision, timed apart: what the phases miss is the rest
	int iterations = 0;
	int64_t rolloutTurns = 0; // unit turns played in rollouts
	int64_t replayedActions = 0; // actions applied while walking down the tree
	int units = 0; // alive units in the battle at the decision
	int64_t unitBonuses = 0; // bonuses of those units (all sources)

	// from HypotheticBattleProfile, for this decision
	int64_t unitCopies = 0;
	int64_t unitCopyNs = 0;
	int64_t bonusLists = 0;
	int64_t bonusListNs = 0;

	bool timeBonusLists = false; // VCMI_MCTS_PROFILE=2: also time every bonus list (slower)

	/// starts the counters of HypotheticBattle for this decision
	void begin();
	/// takes the counters of HypotheticBattle and stops them
	void end();

	int64_t totalNs() const;
	/// time the profiling itself costs, from the number of clock reads and the cost of one read
	double overheadNs() const;
	/// one line: total, every phase (ms and share), copies, bonus lists, sizes
	std::string toString() const;

	/// cost of one read of the clock, measured once
	static double clockReadNs();
	static const char * phaseName(Phase phase);

	/// times its block into a phase; does nothing without a profile
	class Scope
	{
		MCTSProfile * profile;
		Phase phase;
		Clock::time_point start;

	public:
		Scope(MCTSProfile * profile_, Phase phase_)
			: profile(profile_), phase(phase_)
		{
			if(profile)
				start = Clock::now();
		}
		~Scope()
		{
			if(profile)
			{
				profile->ns[phase] += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
				profile->calls[phase]++;
			}
		}
		Scope(const Scope &) = delete;
		Scope & operator=(const Scope &) = delete;
	};
};
