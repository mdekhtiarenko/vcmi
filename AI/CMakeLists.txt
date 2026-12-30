#######################################
#        Add subdirectories           #
#######################################

# Combat AI's
if(ENABLE_STUPID_AI)
	add_subdirectory(StupidAI)
endif()

if(ENABLE_BATTLE_AI)
	add_subdirectory(BattleAI)
endif()

if(ENABLE_MMAI)
	add_subdirectory(MMAI)
endif()

if(ENABLE_BATTLE_MODEL)
	add_subdirectory(BattleModel)
	add_subdirectory(BattleAIImprovedModel)
endif()

if(ENABLE_MCTS_AI)
	add_subdirectory(MCTSBattleAI)
endif()

# Adventure AI's
add_subdirectory(EmptyAI)

if(ENABLE_NULLKILLER2_AI)
	add_subdirectory(Nullkiller2)
endif()
