# The battle AI "BattleAIImprovedModel": a copy of BattleAI's decisions on our own battle model (AI/BattleModel).
set(battleAIImprovedModel_SRCS
		BattleAI.cpp
		BattleEvaluator.cpp
		BattleExchangeVariant.cpp
		PossibleSpellcast.cpp
		SpellTargetsEvaluator.cpp
		TacticsHandler.cpp
)

set(battleAIImprovedModel_HEADERS
		StdInc.h

		BattleAI.h
		BattleEvaluator.h
		BattleExchangeVariant.h
		PossibleSpellcast.h
		SpellTargetsEvaluator.h
		TacticsHandler.h
)

assign_source_group(${battleAIImprovedModel_SRCS} ${battleAIImprovedModel_HEADERS})

add_library(BattleAIImprovedModel OBJECT ${battleAIImprovedModel_SRCS} ${battleAIImprovedModel_HEADERS})
target_compile_definitions(BattleAIImprovedModel PRIVATE VCMI_DLL=1)

target_include_directories(BattleAIImprovedModel PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(BattleAIImprovedModel PRIVATE vcmiMain)

vcmi_set_output_dir(BattleAIImprovedModel "AI")
enable_pch(BattleAIImprovedModel)
