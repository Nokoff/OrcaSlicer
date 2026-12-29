# slic3rutils tests require libslic3r_gui (contains Http.cpp).
# Skip entirely when GUI is disabled.
if (NOT SLIC3R_GUI)
    return()
endif()

get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)
add_executable(${_TEST_NAME}_tests
    ${_TEST_NAME}_tests_main.cpp
    SnapLogClient_test.cpp
    PartPlate_test.cpp
    LargeMeshLoad_test.cpp
    LocalRequest_test.cpp
    CollabConnection_test.cpp
    ProjectPaths_test.cpp
    DownloaderFileGet_test.cpp
    ../../src/app_common/SentryWrapper.cpp
    ../../src/app_common/bury_point.cpp
    ../../src/common_func/common_func.cpp
    )
target_compile_definitions(${_TEST_NAME}_tests PRIVATE BURY_EXPORTS)
if (MSVC)
    target_sources(${_TEST_NAME}_tests PRIVATE ../../src/app_common/BaseException.cpp ../../src/app_common/StackWalker.cpp)
    set_source_files_properties(../../src/common_func/common_func.cpp PROPERTIES
        COMPILE_OPTIONS /FI"${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/pchheader.hpp")
endif()

find_package(JPEG REQUIRED)
find_package(PNG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(libnoise REQUIRED)
find_package(Qhull 7.2 QUIET)

if (SLIC3R_WX_STABLE)
    find_package(wxWidgets 3.0 REQUIRED COMPONENTS base core adv html gl aui net media webview)
else ()
    find_package(wxWidgets 3.1 REQUIRED COMPONENTS base core adv html gl aui net media webview)
endif ()
include(${wxWidgets_USE_FILE})

if(UNIX AND NOT APPLE)
    target_link_options(${_TEST_NAME}_tests PRIVATE "-Wl,--no-as-needed")
endif()
if(TARGET libslic3r_gui)
    # BitmapCache.cpp supplies nanoSVG when the full GUI is linked.
    set(_GUI_TEST_LINK_LIBS ${TEST_LINK_LIBS})
    list(REMOVE_ITEM _GUI_TEST_LINK_LIBS test_nanosvg_impl)
    target_link_libraries(${_TEST_NAME}_tests PRIVATE libslic3r_gui ${_GUI_TEST_LINK_LIBS})
else()
    target_link_libraries(${_TEST_NAME}_tests PRIVATE ${TEST_LINK_LIBS})
endif()
if (MSVC)
    target_link_libraries(${_TEST_NAME}_tests PRIVATE Setupapi.lib)
endif ()
set_property(TARGET ${_TEST_NAME}_tests PROPERTY FOLDER "tests")

add_executable(gateway_tests
    gateway_tests_main.cpp
    ConnectionProcessManager_test.cpp
    GatewayProtocol_test.cpp
    GatewayService_test.cpp
    GatewayDevice_test.cpp
    GatewayAccount_test.cpp
    HttpCallback_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/ConnectionProcessManager.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/GatewayProtocol.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/GatewayService.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/GatewayDevice.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/GatewayAccount.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/Http.cpp
    )
target_link_libraries(gateway_tests test_common libslic3r boost_libs libcurl OpenSSL::SSL OpenSSL::Crypto app_common)
if (MSVC)
    target_compile_definitions(gateway_tests PRIVATE _WIN32_WINNT=0x0601 NOMINMAX)
endif ()
set_property(TARGET gateway_tests PROPERTY FOLDER "tests")

if (WIN32)
    if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
        Snapmaker_Orca_copy_dlls(COPY_DLLS "Debug" "d" output_dlls_Debug)
    elseif("${CMAKE_BUILD_TYPE}" STREQUAL "RelWithDebInfo")
        Snapmaker_Orca_copy_dlls(COPY_DLLS "RelWithDebInfo" "" output_dlls_Release)
    else()
        Snapmaker_Orca_copy_dlls(COPY_DLLS "Release" "" output_dlls_Release)
    endif()
endif()

catch_discover_tests(${_TEST_NAME}_tests TEST_PREFIX "${_TEST_NAME}: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})
catch_discover_tests(gateway_tests TEST_PREFIX "gateway: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})

add_executable(spoolman_tests
    Spoolman_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/Spoolman.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/Http.cpp
    )
target_link_libraries(spoolman_tests test_common libslic3r boost_libs libcurl OpenSSL::SSL OpenSSL::Crypto)
if (MSVC)
    target_compile_definitions(spoolman_tests PRIVATE _WIN32_WINNT=0x0601 NOMINMAX)
endif ()
set_property(TARGET spoolman_tests PROPERTY FOLDER "tests")
catch_discover_tests(spoolman_tests TEST_PREFIX "spoolman: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})
# add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests "${CATCH_EXTRA_ARGS} exclude:[NotWorking]")

# The file moves of My Files decide whether the user's files survive, so test them without the GUI.
add_executable(my_files_move_tests
    MyFilesMove_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/MyFilesMove.cpp
    )
target_include_directories(my_files_move_tests PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(my_files_move_tests Catch2::Catch2WithMain boost_libs)
set_property(TARGET my_files_move_tests PROPERTY FOLDER "tests")
catch_discover_tests(my_files_move_tests TEST_PREFIX "my_files_move: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})

# A mistake here sends users to the wrong build or hides new releases, so test it without the GUI.
add_executable(fork_release_tests
    ForkRelease_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/slic3r/Utils/ForkRelease.cpp
    )
target_include_directories(fork_release_tests PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/deps_src)
target_link_libraries(fork_release_tests Catch2::Catch2WithMain)
set_property(TARGET fork_release_tests PROPERTY FOLDER "tests")
catch_discover_tests(fork_release_tests TEST_PREFIX "fork_release: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})

set(_FILAMENT_TEST_NAME filament_dropdown_mapping)
add_executable(${_FILAMENT_TEST_NAME}_tests FilamentDropDown_test.cpp)
target_compile_definitions(${_FILAMENT_TEST_NAME}_tests PRIVATE wxDEBUG_LEVEL=0)
target_include_directories(${_FILAMENT_TEST_NAME}_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/libslic3r
    ${PROJECT_SOURCE_DIR}/deps_src
    ${Boost_INCLUDE_DIR}
    ${wxWidgets_INCLUDE_DIRS})
if (WIN32 AND wxWidgets_LIB_DIR AND wxWidgets_CONFIGURATION)
    target_include_directories(${_FILAMENT_TEST_NAME}_tests PRIVATE
        "${wxWidgets_LIB_DIR}/${wxWidgets_CONFIGURATION}")
endif ()
target_link_libraries(${_FILAMENT_TEST_NAME}_tests PRIVATE
    Catch2::Catch2WithMain
    ${wxWidgets_LIBRARIES}
    JPEG::JPEG
    PNG::PNG
    ZLIB::ZLIB
    ${EXPAT_LIBRARIES})
set_property(TARGET ${_FILAMENT_TEST_NAME}_tests PROPERTY FOLDER "tests")
catch_discover_tests(${_FILAMENT_TEST_NAME}_tests TEST_PREFIX "${_FILAMENT_TEST_NAME}: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})

set(_FILAMENT_SORT_TEST_NAME filament_sort)
# The shipped allow-list is a data contract with PresetUpdater (which deploys it) and with the
# loader under test, so the suite reads the real file instead of a copy that could drift from it.
set(_FILAMENT_ALLOW_LIST_FILE ${PROJECT_SOURCE_DIR}/resources/profiles/Snapmaker/filament/filament_allow_list.json)
file(TO_CMAKE_PATH "${_FILAMENT_ALLOW_LIST_FILE}" _FILAMENT_ALLOW_LIST_FILE)
add_executable(${_FILAMENT_SORT_TEST_NAME}_tests
    FilamentSort_test.cpp
    ${PROJECT_SOURCE_DIR}/src/slic3r/GUI/FilamentSort.cpp)
target_compile_definitions(${_FILAMENT_SORT_TEST_NAME}_tests PRIVATE
    wxDEBUG_LEVEL=0
    "FILAMENT_ALLOW_LIST_FILE=R\"(${_FILAMENT_ALLOW_LIST_FILE})\"")
target_include_directories(${_FILAMENT_SORT_TEST_NAME}_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/src/libslic3r
    ${PROJECT_SOURCE_DIR}/deps_src
    ${Boost_INCLUDE_DIR}
    ${wxWidgets_INCLUDE_DIRS})
if (WIN32 AND wxWidgets_LIB_DIR AND wxWidgets_CONFIGURATION)
    target_include_directories(${_FILAMENT_SORT_TEST_NAME}_tests PRIVATE
        "${wxWidgets_LIB_DIR}/${wxWidgets_CONFIGURATION}")
endif ()
target_link_libraries(${_FILAMENT_SORT_TEST_NAME}_tests PRIVATE
    Catch2::Catch2WithMain
    ${wxWidgets_LIBRARIES})
set_property(TARGET ${_FILAMENT_SORT_TEST_NAME}_tests PROPERTY FOLDER "tests")
catch_discover_tests(${_FILAMENT_SORT_TEST_NAME}_tests TEST_PREFIX "${_FILAMENT_SORT_TEST_NAME}: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})

# Exercise the merge planner without linking the whole GUI application.
find_package(wxWidgets REQUIRED COMPONENTS core base)
include(${wxWidgets_USE_FILE})
add_executable(filament_merge_tests
    FilamentMergePlan_test.cpp
    ../../src/slic3r/GUI/filamentsync/FilamentMergePlan.cpp
    ../../src/slic3r/GUI/filamentsync/FilamentSyncAlgorithm.cpp
    ../../src/slic3r/Utils/ColorSpaceConvert.cpp
)
target_link_libraries(filament_merge_tests PRIVATE ${TEST_LINK_LIBS} ${wxWidgets_LIBRARIES})
set_property(TARGET filament_merge_tests PROPERTY FOLDER "tests")
catch_discover_tests(filament_merge_tests TEST_PREFIX "filament_merge: " EXTRA_ARGS ${CATCH_EXTRA_ARGS})
# add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests "${CATCH_EXTRA_ARGS} exclude:[NotWorking]")

# Test the transport without linking or starting the GUI. The broker uses loopback only.
find_package(Python3 QUIET COMPONENTS Interpreter)
if (Python3_Interpreter_FOUND)
    add_executable(mqtt_recovery_probe MQTTRecovery_probe.cpp ../../src/slic3r/Utils/MQTT.cpp)
    target_include_directories(mqtt_recovery_probe PRIVATE ../../src)
    target_link_libraries(mqtt_recovery_probe PRIVATE paho-mqttpp3-static Boost::log Boost::filesystem Boost::thread)
    set_property(TARGET mqtt_recovery_probe PROPERTY FOLDER "tests")
    add_test(NAME mqtt_recovery
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/mqtt_recovery_broker.py $<TARGET_FILE:mqtt_recovery_probe>)
    add_test(NAME mqtt_recovery_cancel
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/mqtt_recovery_broker.py $<TARGET_FILE:mqtt_recovery_probe> cancel)
    set_tests_properties(mqtt_recovery mqtt_recovery_cancel PROPERTIES TIMEOUT 75 LABELS "network")
endif()
