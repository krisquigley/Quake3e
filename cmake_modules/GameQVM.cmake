# Game QVMs (qagame, cgame, q3_ui) and the q3lcc/q3asm toolchain.
# Mirrors the "qvm" section of the Makefile. Enabled with -DBUILD_GAME_QVM=ON.
#
# Output: <build>/baseq3/vm/{qagame,cgame,ui}.qvm
# Target "qvm-pk3" packs them into <build>/baseq3/zz-quake3e-game.pk3.

SET(QVM_SRC ${CMAKE_CURRENT_SOURCE_DIR}/code)
SET(LCC_DIR ${QVM_SRC}/tools/lcc)
SET(QVM_PK3 zz-quake3e-game.pk3)
SET(QVM_TOOLS_DIR ${CMAKE_BINARY_DIR}/tools)

# --- tools (run on the build host) ---

ADD_EXECUTABLE(lburg ${LCC_DIR}/lburg/lburg.c ${LCC_DIR}/lburg/gram.c)

SET(DAGCHECK_C ${QVM_TOOLS_DIR}/dagcheck.c)
ADD_CUSTOM_COMMAND(
	OUTPUT ${DAGCHECK_C}
	COMMAND ${CMAKE_COMMAND} -E make_directory ${QVM_TOOLS_DIR}
	COMMAND lburg ${LCC_DIR}/src/dagcheck.md ${DAGCHECK_C}
	DEPENDS lburg ${LCC_DIR}/src/dagcheck.md)

FOREACH(F alloc bind bytecode dag decl enode error event expr gen init inits
		input lex list main null output prof profio simp stmt string sym
		symbolic trace tree types)
	LIST(APPEND Q3RCC_SRCS ${LCC_DIR}/src/${F}.c)
ENDFOREACH()
ADD_EXECUTABLE(q3rcc ${Q3RCC_SRCS} ${DAGCHECK_C})
TARGET_INCLUDE_DIRECTORIES(q3rcc PRIVATE ${LCC_DIR}/src)

FOREACH(F cpp lex nlist tokens macro eval include hideset getopt unix)
	LIST(APPEND Q3CPP_SRCS ${LCC_DIR}/cpp/${F}.c)
ENDFOREACH()
ADD_EXECUTABLE(q3cpp ${Q3CPP_SRCS})

ADD_EXECUTABLE(q3lcc ${LCC_DIR}/etc/lcc.c ${LCC_DIR}/etc/bytecode.c)
ADD_DEPENDENCIES(q3lcc q3rcc q3cpp)

ADD_EXECUTABLE(q3asm ${QVM_SRC}/tools/asm/q3asm.c ${QVM_SRC}/tools/asm/cmdlib.c)

FOREACH(T lburg q3rcc q3cpp q3lcc q3asm)
	SET_TARGET_PROPERTIES(${T} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${QVM_TOOLS_DIR})
	IF(NOT MSVC)
		TARGET_COMPILE_OPTIONS(${T} PRIVATE -fno-strict-aliasing -Wno-unused-result
			-Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -Wno-discarded-qualifiers)
		TARGET_LINK_LIBRARIES(${T} m)
	ENDIF()
ENDFOREACH()

# --- QVMs ---

FILE(GLOB QVM_HEADERS
	${QVM_SRC}/game/*.h ${QVM_SRC}/cgame/*.h ${QVM_SRC}/q3_ui/*.h ${QVM_SRC}/ui/*.h
	${QVM_SRC}/botlib/botlib.h ${QVM_SRC}/botlib/be_*.h ${QVM_SRC}/renderercommon/tr_types.h
	${QVM_SRC}/qcommon/q_shared.h ${QVM_SRC}/qcommon/q_platform.h ${QVM_SRC}/qcommon/surfaceflags.h)

# ADD_QVM(name define syscalls.asm sources...)  -- first source must hold vmMain
FUNCTION(ADD_QVM NAME DEFINE SYSCALLS)
	SET(ASM_FILES "")
	FOREACH(SRC ${ARGN})
		GET_FILENAME_COMPONENT(BASE ${SRC} NAME_WE)
		SET(ASM ${CMAKE_BINARY_DIR}/baseq3/${NAME}/${BASE}.asm)
		ADD_CUSTOM_COMMAND(
			OUTPUT ${ASM}
			COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/baseq3/${NAME}
			COMMAND $<TARGET_FILE:q3lcc> -D${DEFINE} -o ${ASM} ${QVM_SRC}/${SRC}
			DEPENDS ${QVM_SRC}/${SRC} ${QVM_HEADERS} q3lcc q3rcc q3cpp
			COMMENT "Q3LCC ${SRC}")
		LIST(APPEND ASM_FILES ${ASM})
	ENDFOREACH()
	SET(QVM ${CMAKE_BINARY_DIR}/baseq3/vm/${NAME}.qvm)
	ADD_CUSTOM_COMMAND(
		OUTPUT ${QVM}
		COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/baseq3/vm
		COMMAND $<TARGET_FILE:q3asm> -o ${QVM} ${ASM_FILES} ${QVM_SRC}/${SYSCALLS}
		DEPENDS ${ASM_FILES} ${QVM_SRC}/${SYSCALLS} q3asm
		COMMENT "Q3ASM ${NAME}.qvm")
	ADD_CUSTOM_TARGET(${NAME}_qvm ALL DEPENDS ${QVM})
ENDFUNCTION()

SET(QVM_SHARED qcommon/q_math.c qcommon/q_shared.c)

SET(QAGAME_QVM_SRCS)
FOREACH(F g_main ai_chat ai_cmd ai_dmnet ai_dmq3 ai_main ai_team ai_vcmd bg_misc
		bg_pmove bg_slidemove bg_lib bg_physics bg_skeleton g_active g_arenas g_bot g_client g_cmds
		g_combat g_items g_mem g_misc g_missile g_mover g_session g_spawn
		g_svcmds g_target g_team g_trigger g_utils g_weapon)
	LIST(APPEND QAGAME_QVM_SRCS game/${F}.c)
ENDFOREACH()
ADD_QVM(qagame QAGAME game/g_syscalls.asm ${QAGAME_QVM_SRCS} ${QVM_SHARED})

SET(CGAME_QVM_SRCS cgame/cg_main.c game/bg_misc.c game/bg_pmove.c game/bg_slidemove.c game/bg_lib.c game/bg_physics.c game/bg_skeleton.c)
FOREACH(F cg_consolecmds cg_draw cg_drawtools cg_effects cg_ents cg_event cg_info
		cg_localents cg_marks cg_particles cg_players cg_playerstate cg_predict
		cg_scoreboard cg_servercmds cg_snapshot cg_view cg_weapons)
	LIST(APPEND CGAME_QVM_SRCS cgame/${F}.c)
ENDFOREACH()
ADD_QVM(cgame CGAME cgame/cg_syscalls.asm ${CGAME_QVM_SRCS} ${QVM_SHARED})

SET(UI_QVM_SRCS q3_ui/ui_main.c game/bg_misc.c game/bg_lib.c)
FOREACH(F ui_addbots ui_atoms ui_cdkey ui_cinematics ui_confirm ui_connect
		ui_controls2 ui_credits ui_demo2 ui_display ui_gameinfo ui_ingame
		ui_loadconfig ui_menu ui_mfield ui_mods ui_network ui_options
		ui_playermodel ui_players ui_playersettings ui_preferences ui_qmenu
		ui_removebots ui_saveconfig ui_serverinfo ui_servers2 ui_setup ui_sound
		ui_sparena ui_specifyserver ui_splevel ui_sppostgame ui_spskill
		ui_startserver ui_team ui_teamorders ui_video)
	LIST(APPEND UI_QVM_SRCS q3_ui/${F}.c)
ENDFOREACH()
ADD_QVM(ui UI ui/ui_syscalls.asm ${UI_QVM_SRCS} ${QVM_SHARED})

ADD_CUSTOM_TARGET(qvm-pk3
	COMMAND ${CMAKE_COMMAND} -E tar cf ${QVM_PK3} --format=zip vm/qagame.qvm vm/cgame.qvm vm/ui.qvm
	WORKING_DIRECTORY ${CMAKE_BINARY_DIR}/baseq3
	DEPENDS qagame_qvm cgame_qvm ui_qvm
	COMMENT "PK3 baseq3/${QVM_PK3}")
