# Our own model of a battle: HypotheticBattle with our fixes, so that it plays a battle as the server does,
# with what a player sees of the enemy. Used by MCTSBattleAI and BattleAIImprovedModel.
# BattleAI keeps the model of clean VCMI, so that it stays a fixed opponent while this model changes.
set(battleModel_SRCS
		AttackPossibility.cpp
		PotentialTargets.cpp
		StackWithBonuses.cpp
)

set(battleModel_HEADERS
		StdInc.h

		AttackPossibility.h
		PotentialTargets.h
		StackWithBonuses.h
)

assign_source_group(${battleModel_SRCS} ${battleModel_HEADERS})

add_library(BattleModel OBJECT ${battleModel_SRCS} ${battleModel_HEADERS})
target_compile_definitions(BattleModel PRIVATE VCMI_DLL=1)

target_include_directories(BattleModel PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(BattleModel PRIVATE vcmiMain)

vcmi_set_output_dir(BattleModel "AI")
enable_pch(BattleModel)
