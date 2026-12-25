/*
 * MCTSProfile.cpp, part of VCMI engine (coursework experiment, not for upstream)
 *
 * License: GNU General Public License v2.0 or later
 */
#include "StdInc.h"
#include "MCTSProfile.h"

#include "../BattleAI/StackWithBonuses.h"

#include <sstream>

void MCTSProfile::begin()
{
	HypotheticBattleProfile::enabled = true;
	HypotheticBattleProfile::timeBonusLists = timeBonusLists;
	HypotheticBattleProfile::unitCopies = 0;
	HypotheticBattleProfile::unitCopyNs = 0;
	HypotheticBattleProfile::bonusLists = 0;
	HypotheticBattleProfile::bonusListNs = 0;
}

void MCTSProfile::end()
{
	HypotheticBattleProfile::enabled = false;
	unitCopies = HypotheticBattleProfile::unitCopies;
	unitCopyNs = HypotheticBattleProfile::unitCopyNs;
	bonusLists = HypotheticBattleProfile::bonusLists;
	bonusListNs = HypotheticBattleProfile::bonusListNs;
}

int64_t MCTSProfile::totalNs() const
{
	int64_t total = 0;
	for(auto v : ns)
		total += v;
	return total;
}

double MCTSProfile::overheadNs() const
{
	int64_t reads = 2 * (unitCopies + (timeBonusLists ? bonusLists : 0));
	for(auto c : calls)
		reads += 2 * c;
	return reads * clockReadNs();
}

double MCTSProfile::clockReadNs()
{
	static const double cost = []()
	{
		constexpr int reads = 100000;
		const auto start = Clock::now();
		for(int i = 0; i < reads; ++i)
			[[maybe_unused]] volatile auto read = Clock::now().time_since_epoch().count();
		return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / reads;
	}();
	return cost;
}

const char * MCTSProfile::phaseName(Phase phase)
{
	static const char * names[COUNT] = {"setup", "reuse", "copy", "select", "expand", "replay", "rspell", "ractions", "rpick", "rapply", "eval", "backprop", "finish"};
	return names[phase];
}

std::string MCTSProfile::toString() const
{
	const double total = std::max<int64_t>(1, totalNs());
	auto ms = [](int64_t v) { return static_cast<double>(v) / 1e6; };
	std::ostringstream out;
	out.precision(4);
	out << "profile_ms=" << ms(totalNs()) << " untimed_ms=" << ms(std::max<int64_t>(0, wallNs - totalNs())) << " iters=" << iterations << " units=" << units << " bonuses=" << unitBonuses;
	for(int p = 0; p < COUNT; ++p)
		out << " " << phaseName(static_cast<Phase>(p)) << "=" << ms(ns[p]) << "/" << calls[p] << "/" << 100.0 * ns[p] / total << "%";
	out << " unitcopies=" << unitCopies << " unitcopy_ms=" << ms(unitCopyNs) << " bonuslists=" << bonusLists;
	if(timeBonusLists)
		out << " bonuslist_ms=" << ms(bonusListNs);
	out
		<< " rturns=" << rolloutTurns << " replayed=" << replayedActions
		<< " overhead_ms=" << overheadNs() / 1e6;
	return out.str();
}
