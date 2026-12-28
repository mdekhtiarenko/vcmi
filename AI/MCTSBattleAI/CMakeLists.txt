# The search's own model of a battle: a copy of BattleAI (namespace MCTSModel) with our fixes of HypotheticBattle.
# BattleAI itself keeps the model of clean VCMI, so that it stays a fixed opponent while this model changes.
# The copy's own CBattleAI is the battle AI "BattleAIImprovedModel": BattleAI's decisions on this model.
set(mctsModel_SRCS
		model/AttackPossibility.cpp
		model/BattleAI.cpp
		model/BattleEvaluator.cpp
		model/BattleExchangeVariant.cpp
		model/PossibleSpellcast.cpp
		model/PotentialTargets.cpp
		model/SpellTargetsEvaluator.cpp
		model/StackWithBonuses.cpp
		model/TacticsHandler.cpp
)

set(mctsModel_HEADERS
		model/AttackPossibility.h
		model/BattleAI.h
		model/BattleEvaluator.h
		model/BattleExchangeVariant.h
		model/PossibleSpellcast.h
		model/PotentialTargets.h
		model/SpellTargetsEvaluator.h
		model/StackWithBonuses.h
		model/TacticsHandler.h
)

set(mctsBattleAI_SRCS
		MCTSBattleAI.cpp
		${mctsModel_SRCS}
)

set(mctsBattleAI_HEADERS
		StdInc.h

		MCTSBattleAI.h
		${mctsModel_HEADERS}
)

assign_source_group(${mctsBattleAI_SRCS} ${mctsBattleAI_HEADERS})

add_library(MCTSBattleAI OBJECT ${mctsBattleAI_SRCS} ${mctsBattleAI_HEADERS})
target_compile_definitions(MCTSBattleAI PRIVATE VCMI_DLL=1)

target_include_directories(MCTSBattleAI PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(MCTSBattleAI PRIVATE vcmiMain)

vcmi_set_output_dir(MCTSBattleAI "AI")
enable_pch(MCTSBattleAI)
