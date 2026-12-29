# The MCTS battle AI. It plans on our own model of a battle (AI/BattleModel), which has our fixes of HypotheticBattle.
set(mctsBattleAI_SRCS
		MCTSBattleAI.cpp
)

set(mctsBattleAI_HEADERS
		StdInc.h

		MCTSBattleAI.h
)

assign_source_group(${mctsBattleAI_SRCS} ${mctsBattleAI_HEADERS})

add_library(MCTSBattleAI OBJECT ${mctsBattleAI_SRCS} ${mctsBattleAI_HEADERS})
target_compile_definitions(MCTSBattleAI PRIVATE VCMI_DLL=1)

target_include_directories(MCTSBattleAI PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(MCTSBattleAI PRIVATE vcmiMain)

vcmi_set_output_dir(MCTSBattleAI "AI")
enable_pch(MCTSBattleAI)
