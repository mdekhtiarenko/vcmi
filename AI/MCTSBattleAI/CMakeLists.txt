set(mctsBattleAI_SRCS
		MCTSBattleAI.cpp
		MCTSProfile.cpp
)

set(mctsBattleAI_HEADERS
		StdInc.h

		MCTSBattleAI.h
		MCTSProfile.h
)

assign_source_group(${mctsBattleAI_SRCS} ${mctsBattleAI_HEADERS})

add_library(MCTSBattleAI OBJECT ${mctsBattleAI_SRCS} ${mctsBattleAI_HEADERS})
target_compile_definitions(MCTSBattleAI PRIVATE VCMI_DLL=1)

target_include_directories(MCTSBattleAI PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# BattleAI provides the forward model (HypotheticBattle, AttackPossibility, PotentialTargets)
target_link_libraries(MCTSBattleAI PRIVATE vcmiMain BattleAI)

vcmi_set_output_dir(MCTSBattleAI "AI")
enable_pch(MCTSBattleAI)
