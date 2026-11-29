include(CTest)
if(BUILD_TESTING)
    add_executable(tcnyc_scene_nodes_test
        "${TCNYC_REPO}/tests/scene_nodes.cpp"
        "${TCNYC_REPO}/src/game/scene_nodes.cpp"
        "${TCNYC_REPO}/sdk/runtime/kernel/memory.cpp"
        "${TCNYC_REPO}/sdk/runtime/core/log.cpp")
    target_include_directories(tcnyc_scene_nodes_test PRIVATE
        "${TCNYC_REPO}/src" "${TCNYC_REPO}/src/game" "${TCNYC_REPO}/sdk/runtime")
    if(TCNYC_PAL)
        target_compile_definitions(tcnyc_scene_nodes_test PRIVATE TCNYC_PAL=1)
        if(TCNYC_PAL_EU)
            target_compile_definitions(tcnyc_scene_nodes_test PRIVATE TCNYC_PAL_EU=1)
        endif()
    endif()
    add_test(NAME scene_nodes COMMAND tcnyc_scene_nodes_test)

    add_executable(tcnyc_rep_stos_test "${TCNYC_REPO}/tests/rep_stos.cpp")
    target_include_directories(tcnyc_rep_stos_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    add_test(NAME rep_stos COMMAND tcnyc_rep_stos_test)

    add_executable(tcnyc_dsound_mix_test "${TCNYC_REPO}/tests/dsound_mix.cpp")
    target_include_directories(tcnyc_dsound_mix_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    add_test(NAME dsound_mix COMMAND tcnyc_dsound_mix_test)

    add_executable(tcnyc_display_graphics_test "${TCNYC_REPO}/tests/display_graphics_options.cpp")
    target_include_directories(tcnyc_display_graphics_test PRIVATE "${TCNYC_REPO}/src")
    add_test(NAME display_graphics_options COMMAND tcnyc_display_graphics_test)

    add_executable(tcnyc_controller_look_test "${TCNYC_REPO}/tests/controller_look.cpp")
    target_include_directories(tcnyc_controller_look_test PRIVATE "${TCNYC_REPO}/src")
    add_test(NAME controller_look COMMAND tcnyc_controller_look_test)

    add_executable(tcnyc_game_source_test "${TCNYC_REPO}/tests/game_source.cpp")
    target_include_directories(tcnyc_game_source_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    add_test(NAME game_source COMMAND tcnyc_game_source_test)

    add_executable(tcnyc_guest_format_test "${TCNYC_REPO}/tests/guest_format.cpp")
    target_include_directories(tcnyc_guest_format_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    add_test(NAME guest_format COMMAND tcnyc_guest_format_test)

    add_executable(tcnyc_target_lifetime_test "${TCNYC_REPO}/tests/target_lifetime.cpp"
        "${TCNYC_REPO}/sdk/runtime/gpu/texture.cpp"
        "${TCNYC_REPO}/sdk/runtime/kernel/memory.cpp"
        "${TCNYC_REPO}/sdk/runtime/core/log.cpp")
    target_include_directories(tcnyc_target_lifetime_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    add_test(NAME target_lifetime COMMAND tcnyc_target_lifetime_test)

    add_executable(tcnyc_crash_log_test "${TCNYC_REPO}/tests/crash_log.cpp")
    target_include_directories(tcnyc_crash_log_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    add_test(NAME crash_log COMMAND tcnyc_crash_log_test)
    set_tests_properties(crash_log PROPERTIES TIMEOUT 5)

    if(UNIX AND NOT APPLE)
        add_executable(tcnyc_linux_crash_test
            "${TCNYC_REPO}/tests/linux_crash.cpp"
            "${TCNYC_REPO}/platform/linux/crash_linux.cpp"
            "${TCNYC_REPO}/sdk/runtime/core/log.cpp")
        target_include_directories(tcnyc_linux_crash_test PRIVATE
            "${TCNYC_REPO}/platform/linux"
            "${TCNYC_REPO}/platform/linux/third_party"
            "${TCNYC_REPO}/sdk/runtime")
        target_compile_definitions(tcnyc_linux_crash_test PRIVATE TCNYC_VERSION="test")
        target_link_options(tcnyc_linux_crash_test PRIVATE -Wl,--build-id=sha1)
        target_link_libraries(tcnyc_linux_crash_test PRIVATE pthread dl)
        add_test(NAME linux_crash COMMAND tcnyc_linux_crash_test)
        set_tests_properties(linux_crash PROPERTIES TIMEOUT 15)
    endif()

    add_executable(tcnyc_release_test "${TCNYC_REPO}/tests/release_metadata.cpp" "${TCNYC_REPO}/launcher/updater.cpp")
    target_include_directories(tcnyc_release_test PRIVATE "${TCNYC_REPO}/launcher" "${TCNYC_REPO}/sdk/runtime")
    target_link_libraries(tcnyc_release_test PRIVATE ${TCNYC_TEST_SDL})
    add_test(NAME release_metadata COMMAND tcnyc_release_test)

    add_executable(tcnyc_settings_test "${TCNYC_REPO}/tests/settings_merge.cpp"
        "${TCNYC_REPO}/sdk/runtime/app/settings_store.cpp" "${TCNYC_REPO}/sdk/runtime/core/log.cpp")
    target_include_directories(tcnyc_settings_test PRIVATE "${TCNYC_REPO}/sdk/runtime")
    if(WIN32)
        target_link_libraries(tcnyc_settings_test PRIVATE tomlplusplus::tomlplusplus)
    else()
        target_include_directories(tcnyc_settings_test PRIVATE "${TCNYC_REPO}/platform/linux/third_party")
    endif()
    add_test(NAME settings_merge COMMAND tcnyc_settings_test)
endif()
if(BUILD_TESTING)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        set(fixture_tools "${CMAKE_CURRENT_BINARY_DIR}/updater-fixture-tools")
        add_library(tcnyc_updater_fixture_core STATIC "${TCNYC_REPO}/launcher/updater.cpp")
        target_compile_definitions(tcnyc_updater_fixture_core PRIVATE "TCNYC_UPDATER_TEST_TOOLS=\"${fixture_tools}\"" "TCNYC_VERSION=\"1.0.1\"" TCNYC_PAL_SHA1=1 TCNYC_PAL_EU_SHA1=1)
        target_link_libraries(tcnyc_updater_fixture_core PUBLIC ${TCNYC_TEST_SDL})
        target_include_directories(tcnyc_updater_fixture_core PUBLIC "${TCNYC_REPO}/launcher" PRIVATE "${TCNYC_REPO}/sdk/runtime")
        foreach(version old new)
            add_executable(tcnyc_updater_fixture_${version} "${TCNYC_REPO}/tests/updater_fixture.cpp")
            target_compile_definitions(tcnyc_updater_fixture_${version} PRIVATE "TCNYC_FIXTURE_VERSION=\"${version}\"")
            target_link_libraries(tcnyc_updater_fixture_${version} PRIVATE tcnyc_updater_fixture_core)
        endforeach()
        set(mock_arguments)
        if(WIN32)
            add_executable(tcnyc_mock_curl "${TCNYC_REPO}/tests/updater_mock_curl.cpp")
            target_compile_definitions(tcnyc_mock_curl PRIVATE _CRT_SECURE_NO_WARNINGS)
            if(MINGW)
                target_link_options(tcnyc_mock_curl PRIVATE -municode)
            endif()
            list(APPEND mock_arguments $<TARGET_FILE:tcnyc_mock_curl>)
        endif()
        add_test(NAME updater_integration
            COMMAND "${Python3_EXECUTABLE}" "${TCNYC_REPO}/tests/updater_integration.py"
                $<TARGET_FILE:tcnyc_updater_fixture_old> $<TARGET_FILE:tcnyc_updater_fixture_new> "${fixture_tools}" ${mock_arguments})
        set_tests_properties(updater_integration PROPERTIES TIMEOUT 60)
    endif()
endif()
