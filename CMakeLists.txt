cmake_minimum_required(VERSION 3.20)
project(Civ6PerfLinuxPatch VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(CIV6_PERF_INCLUDE_LUA_SQL "Include SQL/Lua performance layer in the generated modinfo" ON)
option(CIV6_PERF_DEV_BUILD "Enable development defaults (e.g. [Profiler] Enable=1)" ON)

if(CIV6_PERF_DEV_BUILD)
    set(CIV6PERF_DEV_BUILD_VAL 1)
else()
    set(CIV6PERF_DEV_BUILD_VAL 0)
endif()

# Native Linux build mode builds and runs unit tests via ctest.
# Windows cross-compile build mode (with CMAKE_TOOLCHAIN_FILE) builds the two Civ6DllLoader host DLLs.
add_subdirectory(third-party/civ6-xp2-abi)

if(WIN32)
    if(NOT DEFINED CIV6_LOADER_SDK_DIR)
        set(CIV6_LOADER_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Civ6DllLoader/common")
    endif()
    if(NOT EXISTS "${CIV6_LOADER_SDK_DIR}/HookAPI.h")
        message(FATAL_ERROR "HookAPI.h not found in CIV6_LOADER_SDK_DIR=${CIV6_LOADER_SDK_DIR}")
    endif()

    set(CIV6PERF_COMMON_FLAGS
        -O3
        -msse4.2
        -mpopcnt
        -mbmi
        -mbmi2
        -mlzcnt
        -ffunction-sections
        -fdata-sections
        -DNDEBUG
        -DWIN32_LEAN_AND_MEAN
        -DNOMINMAX
        -DUNICODE
        -D_UNICODE
        -DCIV6PERF_VERSION_STR=\"${PROJECT_VERSION}\"
        -DCIV6PERF_DEV_BUILD=${CIV6PERF_DEV_BUILD_VAL}
        -DCIV6PERF_PROFILER_DEFAULT_ENABLE=${CIV6PERF_DEV_BUILD_VAL}
        -fms-extensions
        -Wall
        -Wextra
        -Wno-unknown-pragmas
        -Wno-unused-function
        -Wno-missing-field-initializers
        -Wno-comment
    )

    set(CIV6PERF_LINK_FLAGS
        -static
        -static-libgcc
        -static-libstdc++
        -pthread
        -Wl,--enable-stdcall-fixup
        -Wl,--gc-sections
        -Wl,-s
    )

    function(add_civ6perf_host target_name kind_macro description)
        set(options)
        set(oneValueArgs)
        set(multiValueArgs SOURCES LIBRARIES)
        cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

        set(TARGET_NAME "${target_name}")
        set(TARGET_DESCRIPTION "${description}")
        set(rc_gen "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_version.rc")
        set(res_obj "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_version.res.o")

        configure_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/hosts/version.rc.in"
            "${rc_gen}"
            @ONLY
        )
        add_custom_command(
            OUTPUT "${res_obj}"
            COMMAND ${CMAKE_RC_COMPILER}
                -O coff
                -i "${rc_gen}"
                -o "${res_obj}"
            DEPENDS "${rc_gen}"
            COMMENT "Compiling ${target_name} version resource"
        )

        # Compile host + all module .cpp files directly into the DLL target so static
        # REGISTER_*_PERF_MODULE constructors are guaranteed never to be dead-stripped.
        add_library(${target_name} SHARED
            ${ARG_SOURCES}
            "${res_obj}"
        )
        set_target_properties(${target_name} PROPERTIES
            PREFIX ""
            OUTPUT_NAME "${target_name}"
            SUFFIX ".dll"
        )
        target_include_directories(${target_name} PRIVATE
            "${CIV6_LOADER_SDK_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}"
        )
        target_compile_definitions(${target_name} PRIVATE ${kind_macro})
        target_compile_options(${target_name} PRIVATE ${CIV6PERF_COMMON_FLAGS})
        target_link_options(${target_name} PRIVATE ${CIV6PERF_LINK_FLAGS})
        target_link_libraries(${target_name} PRIVATE kernel32 user32 civ6_xp2_abi ${ARG_LIBRARIES})
    endfunction()

    # ---- Static mimalloc v3.7.3 (single-TU bridge over untouched submodule, portable SSE4.2 baseline) ----
    add_library(mimalloc_static STATIC
        modules/global/allocator_fast/MimallocFastBridge.c
    )
    target_include_directories(mimalloc_static PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/third-party/mimalloc/include"
    )
    target_include_directories(mimalloc_static PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third-party/mimalloc/src"
    )
    target_compile_definitions(mimalloc_static PRIVATE
        MI_STATIC_LIB=1
        MI_WIN_NOREDIRECT=1
        MI_SKIP_COLLECT_ON_EXIT=1
        MI_STAT=0
        MI_SECURE=0
        WIN32_LEAN_AND_MEAN
        NDEBUG
    )
    target_compile_options(mimalloc_static PRIVATE
        -O3
        -msse4.2
        -mpopcnt
        -mbmi
        -mbmi2
        -mlzcnt
        -ffunction-sections
        -fdata-sections
        -Wno-unused-function
        -Wno-unused-parameter
        -Wno-unused-variable
        -Wno-sign-compare
    )

    # ---- Global Host DLL (exe domain: DX11 + DX12) ----
    # To add a new Global optimization, drop a module under modules/global/ and list its .cpp here.
    set(GLOBAL_MODULE_SOURCES
        hosts/GlobalHost.cpp
        modules/global/allocator_fast/AllocatorFastModule.cpp
        modules/global/sync_fix/SyncFixModule.cpp
        modules/global/save_list/SaveListModule.cpp
        modules/global/mod_query/ModQueryModule.cpp
        modules/global/fast_io/FastIOModule.cpp
        modules/global/engine/EngineModule.cpp
        modules/global/sqlite_fast/SqliteFastModule.cpp
        modules/global/load_fast/LoadFastModule.cpp
        modules/global/fts_fast/FtsFastModule.cpp
        modules/global/string_intern/StringInternModule.cpp
        modules/global/save_fast/SaveFastModule.cpp
        modules/global/render_pool/RenderPoolModule.cpp
    )

    add_civ6perf_host(
        Civ6PerfLinux_Global
        CIV6_PLUGIN_GLOBAL
        "Civ6 Linux/Proton Performance Patch - Global Host (Civ6DllLoader)"
        SOURCES ${GLOBAL_MODULE_SOURCES}
        LIBRARIES mimalloc_static psapi advapi32 bcrypt
    )

    # ---- GameCore Host DLL (GameCore_XP2 domain) ----
    # To add a new GameCore optimization, drop a module under modules/gamecore/ and list its .cpp here.
    set(GAMECORE_MODULE_SOURCES
        hosts/GameCoreHost.cpp
        modules/gamecore/great_works/GreatWorksModule.cpp
        modules/gamecore/plot_scan/PlotScanModule.cpp
        modules/gamecore/building_yields/BuildingYieldsModule.cpp
        modules/gamecore/effects_fast/EffectsFastModule.cpp
        modules/gamecore/pathfinder_fast/PathfinderFastModule.cpp
        modules/gamecore/def_find_fast/DefFindFastModule.cpp
        modules/gamecore/improvement_table_fast/ImprovementTableModule.cpp
        modules/gamecore/rules_table_fast/RulesTableModule.cpp
        modules/gamecore/city_eval_cache/CityEvalCacheModule.cpp
        modules/gamecore/sync_tracked_fast/SyncTrackedModule.cpp
        modules/gamecore/trade_path_fast/TradePathModule.cpp
        modules/gamecore/core_lookup_fast/CoreLookupModule.cpp
        modules/gamecore/world_congress_fix/WorldCongressFixModule.cpp
        modules/gamecore/profiler/ProfilerModule.cpp
    )

    add_civ6perf_host(
        Civ6PerfLinux_GameCore
        CIV6_PLUGIN_GAMECORE
        "Civ6 Linux/Proton Performance Patch - GameCore Host (Civ6DllLoader)"
        SOURCES ${GAMECORE_MODULE_SOURCES}
    )

    # Generate modinfo with or without the SQL/Lua layer (Optimization Config UI is always included).
    if(CIV6_PERF_INCLUDE_LUA_SQL)
        set(MODINFO_FRONTEND_ACTIONS
"  <FrontEndActions>
    <ImportFiles id=\"Civ6PerfLinux_ConfigUI_FrontEnd\">
      <Properties><LoadOrder>20100</LoadOrder></Properties>
      <File>UI/FrontEnd/FrontEndUI_Civ6PerfConfig.xml</File>
      <File>UI/FrontEnd/FrontEndUI_Civ6PerfConfig.lua</File>
    </ImportFiles>
    <ImportFiles id=\"Civ6PerfLinux_LoadScreen_FrontEnd\" criteria=\"Civ6PerfLinux_UpstreamNotInUse\">
      <Properties><LoadOrder>20000</LoadOrder></Properties>
      <File>UI/FrontEnd/LoadSaveMenu_Shared.lua</File>
    </ImportFiles>
  </FrontEndActions>")
        set(MODINFO_INGAME_ACTIONS
"  <InGameActions>
    <UpdateDatabase id=\"Civ6PerfLinux_CreateIndexes\" criteria=\"Civ6PerfLinux_UpstreamNotInUse\">
      <Properties><LoadOrder>-100000</LoadOrder></Properties>
      <File>SQL/AutoCivPerf_CreateIndexes.sql</File>
    </UpdateDatabase>
    <UpdateDatabase id=\"Civ6PerfLinux_DropIndexes\" criteria=\"Civ6PerfLinux_UpstreamNotInUse\">
      <Properties><LoadOrder>100000000</LoadOrder></Properties>
      <File>SQL/AutoCivPerf_DropIndexes.sql</File>
    </UpdateDatabase>
    <ImportFiles id=\"Civ6PerfLinux_LoadScreen_InGame\" criteria=\"Civ6PerfLinux_UpstreamNotInUse\">
      <Properties><LoadOrder>20000</LoadOrder></Properties>
      <File>UI/FrontEnd/LoadSaveMenu_Shared.lua</File>
    </ImportFiles>
    <AddGameplayScripts id=\"Civ6PerfLinux_LuaFix_Gameplay\" criteria=\"Civ6PerfLinux_UpstreamNotInUse\">
      <Properties><LoadOrder>300010</LoadOrder></Properties>
      <File>Civ6Performance_LuaFix.lua</File>
    </AddGameplayScripts>
  </InGameActions>")
        set(MODINFO_LUA_SQL_FILES
"    <File>SQL/AutoCivPerf_CreateIndexes.sql</File>
    <File>SQL/AutoCivPerf_DropIndexes.sql</File>
    <File>UI/FrontEnd/LoadSaveMenu_Shared.lua</File>
    <File>Civ6Performance_LuaFix.lua</File>")
    else()
        set(MODINFO_FRONTEND_ACTIONS
"  <FrontEndActions>
    <ImportFiles id=\"Civ6PerfLinux_ConfigUI_FrontEnd\">
      <Properties><LoadOrder>20100</LoadOrder></Properties>
      <File>UI/FrontEnd/FrontEndUI_Civ6PerfConfig.xml</File>
      <File>UI/FrontEnd/FrontEndUI_Civ6PerfConfig.lua</File>
    </ImportFiles>
  </FrontEndActions>")
        set(MODINFO_INGAME_ACTIONS "")
        set(MODINFO_LUA_SQL_FILES "")
    endif()

    math(EXPR MODINFO_VERSION_INT "${PROJECT_VERSION_MAJOR} * 10000 + ${PROJECT_VERSION_MINOR} * 100 + ${PROJECT_VERSION_PATCH}")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/Civ6PerfLinuxPatch.modinfo.in"
        "${CMAKE_CURRENT_BINARY_DIR}/Civ6PerfLinuxPatch.modinfo"
        @ONLY
    )

    # Generate Civ6PerfLinux.ini with build-mode [Profiler] defaults (1 in dev, 0 in release).
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/Civ6PerfLinux.ini"
    )
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/assets/Civ6PerfLinux.ini" _ini_content)
    string(FIND "${_ini_content}" "[Profiler]" _prof_pos)
    if(_prof_pos EQUAL -1)
        message(FATAL_ERROR "[Profiler] section missing from assets/Civ6PerfLinux.ini")
    endif()
    string(SUBSTRING "${_ini_content}" 0 ${_prof_pos} _ini_head)
    string(SUBSTRING "${_ini_content}" ${_prof_pos} -1 _ini_tail)
    string(FIND "${_ini_tail}" "\n[" _next_sec_pos)
    if(_next_sec_pos GREATER -1)
        string(SUBSTRING "${_ini_tail}" 0 ${_next_sec_pos} _prof_sec)
        string(SUBSTRING "${_ini_tail}" ${_next_sec_pos} -1 _ini_rest)
    else()
        set(_prof_sec "${_ini_tail}")
        set(_ini_rest "")
    endif()
    string(REGEX REPLACE "\nEnable=[01]" "\nEnable=${CIV6PERF_DEV_BUILD_VAL}" _prof_sec "${_prof_sec}")
    string(REGEX REPLACE "\nLogEveryTurn=[01]" "\nLogEveryTurn=${CIV6PERF_DEV_BUILD_VAL}" _prof_sec "${_prof_sec}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/Civ6PerfLinux.ini" "${_ini_head}${_prof_sec}${_ini_rest}")
else()
    enable_testing()
    include_directories("${CMAKE_CURRENT_SOURCE_DIR}/third-party/civ6-xp2-abi/include")

    set(HOST_TEST_FLAGS -O2 -Wall -Wextra -Wno-unused-function)

    add_executable(test_core tests/test_core.cpp)
    target_include_directories(test_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_core PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME core_framework COMMAND test_core)

    add_executable(test_syncfix_core tests/test_syncfix_core.cpp)
    target_include_directories(test_syncfix_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_syncfix_core PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME syncfix_flatkeymap COMMAND test_syncfix_core)

    add_executable(test_fastio_buffer tests/test_fastio_buffer.cpp)
    target_include_directories(test_fastio_buffer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_fastio_buffer PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME fastio_write_window COMMAND test_fastio_buffer)

    add_executable(test_read_cache tests/test_read_cache.cpp)
    target_include_directories(test_read_cache PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_read_cache PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME savelist_read_ahead_pool COMMAND test_read_cache)

    add_executable(test_sqlite_policy tests/test_sqlite_policy.cpp)
    target_include_directories(test_sqlite_policy PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_sqlite_policy PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME sqlite_fast_policy COMMAND test_sqlite_policy)

    add_executable(test_profiler tests/test_profiler.cpp)
    target_include_directories(test_profiler PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_profiler PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_profiler_stats COMMAND test_profiler)

    add_executable(test_effects_fast tests/test_effects_fast.cpp)
    target_include_directories(test_effects_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_effects_fast PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_effects_fast COMMAND test_effects_fast)

    add_executable(test_load_fast tests/test_load_fast.cpp)
    target_include_directories(test_load_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_load_fast PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME global_load_fast COMMAND test_load_fast)

    add_executable(test_fts_fast tests/test_fts_fast.cpp)
    target_include_directories(test_fts_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_fts_fast PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME global_fts_fast COMMAND test_fts_fast)

    add_executable(test_string_intern tests/test_string_intern.cpp)
    target_include_directories(test_string_intern PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_string_intern PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_string_intern PRIVATE pthread)
    add_test(NAME global_string_intern COMMAND test_string_intern)

    add_executable(test_save_fast tests/test_save_fast.cpp)
    target_include_directories(test_save_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_save_fast PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_save_fast PRIVATE z pthread)
    add_test(NAME global_save_fast COMMAND test_save_fast)

    add_executable(test_render_pool tests/test_render_pool.cpp)
    target_include_directories(test_render_pool PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_render_pool PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME global_render_pool COMMAND test_render_pool)

    add_executable(test_pathfinder_fast tests/test_pathfinder_fast.cpp)
    target_include_directories(test_pathfinder_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_pathfinder_fast PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_pathfinder_fast PRIVATE pthread)
    add_test(NAME gamecore_pathfinder_fast COMMAND test_pathfinder_fast)

    add_executable(test_city_plot_index tests/test_city_plot_index.cpp)
    target_include_directories(test_city_plot_index PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_city_plot_index PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_city_plot_index COMMAND test_city_plot_index)

    add_executable(test_city_eval_cache tests/test_city_eval_cache.cpp)
    target_include_directories(test_city_eval_cache PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_city_eval_cache PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_city_eval_cache PRIVATE pthread)
    add_test(NAME gamecore_city_eval_cache COMMAND test_city_eval_cache)

    add_executable(test_sync_tracked_fast tests/test_sync_tracked_fast.cpp)
    target_include_directories(test_sync_tracked_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_sync_tracked_fast PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_sync_tracked_fast PRIVATE pthread)
    add_test(NAME gamecore_sync_tracked_fast COMMAND test_sync_tracked_fast)

    add_executable(test_trade_path_fast tests/test_trade_path_fast.cpp)
    target_include_directories(test_trade_path_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_trade_path_fast PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_trade_path_fast PRIVATE pthread)
    add_test(NAME gamecore_trade_path_fast COMMAND test_trade_path_fast)

    add_executable(test_def_find_fast tests/test_def_find_fast.cpp)
    target_include_directories(test_def_find_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_def_find_fast PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_def_find_fast PRIVATE pthread)
    add_test(NAME gamecore_def_find_fast COMMAND test_def_find_fast)

    add_executable(test_improvement_table_fast tests/test_improvement_table_fast.cpp)
    target_include_directories(test_improvement_table_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_improvement_table_fast PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_improvement_table_fast COMMAND test_improvement_table_fast)

    add_executable(test_rules_table_fast tests/test_rules_table_fast.cpp)
    target_include_directories(test_rules_table_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_rules_table_fast PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_rules_table_fast COMMAND test_rules_table_fast)

    add_executable(test_great_works_knapsack tests/test_great_works_knapsack.cpp)
    target_include_directories(test_great_works_knapsack PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_great_works_knapsack PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_great_works_knapsack COMMAND test_great_works_knapsack)

    add_executable(test_core_lookup_fast tests/test_core_lookup_fast.cpp)
    target_include_directories(test_core_lookup_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_core_lookup_fast PRIVATE ${HOST_TEST_FLAGS} -pthread)
    target_link_libraries(test_core_lookup_fast PRIVATE pthread)
    add_test(NAME gamecore_core_lookup_fast COMMAND test_core_lookup_fast)

    add_executable(test_world_congress_fix tests/test_world_congress_fix.cpp)
    target_include_directories(test_world_congress_fix PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_world_congress_fix PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME gamecore_world_congress_fix COMMAND test_world_congress_fix)

    add_executable(test_allocator_fast tests/test_allocator_fast.cpp)
    target_include_directories(test_allocator_fast PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(test_allocator_fast PRIVATE ${HOST_TEST_FLAGS})
    add_test(NAME global_allocator_fast COMMAND test_allocator_fast)

    # Optional Catch2 v3 test & benchmark suite (auto-discovered from superproject third-party/Catch2).
    if(NOT DEFINED CIV6_PERF_CATCH2_DIR)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third-party/Catch2/CMakeLists.txt")
            set(CIV6_PERF_CATCH2_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third-party/Catch2")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third-party/Catch2/CMakeLists.txt")
            set(CIV6_PERF_CATCH2_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third-party/Catch2")
        endif()
    endif()

    if(DEFINED CIV6_PERF_CATCH2_DIR AND EXISTS "${CIV6_PERF_CATCH2_DIR}/CMakeLists.txt")
        add_subdirectory("${CIV6_PERF_CATCH2_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/Catch2" EXCLUDE_FROM_ALL)

        add_executable(civ6perf_catch2_tests
            tests/test_catch2_suite.cpp
        )
        target_include_directories(civ6perf_catch2_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        target_compile_options(civ6perf_catch2_tests PRIVATE ${HOST_TEST_FLAGS} -pthread)
        target_link_libraries(civ6perf_catch2_tests PRIVATE Catch2::Catch2WithMain pthread)
        add_test(NAME catch2_suite COMMAND civ6perf_catch2_tests "~[bench]")
    endif()
endif()
