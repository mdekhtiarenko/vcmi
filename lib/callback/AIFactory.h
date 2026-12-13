/*
 * AIFactory.h, part of VCMI engine
 *
 * Authors: listed in file AUTHORS in main folder
 *
 * License: GNU General Public License v2.0 or later
 * Full text of license available in license.txt file, in main folder
 *
 */
#pragma once

#include "../battle/BattleSide.h"

class CGlobalAI;
class CBattleGameInterface;

namespace AIFactory
{
	DLL_LINKAGE std::shared_ptr<CGlobalAI> createAdventureAI(const std::string & name);
	DLL_LINKAGE std::shared_ptr<CBattleGameInterface> createBattleAI(const std::string & name);

	/// Returns the battle AI set for this side by --attacker-ai / --defender-ai, or fallback.
	DLL_LINKAGE std::string battleAINameForSide(BattleSide side, const std::string & fallback);

	/// Returns true if the given name maps to a battle AI included in this build.
	DLL_LINKAGE bool isAvailableBattleAI(const std::string & name);

	/// Returns true if the given name maps to a known statically-linked adventure AI.
	DLL_LINKAGE bool isAvailableAdventureAI(const std::string & name);
}
