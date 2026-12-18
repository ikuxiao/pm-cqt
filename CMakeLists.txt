cmake_minimum_required(VERSION 3.21)
project(pmc VERSION 0.3.8 LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "pmc targets Windows x64")
endif()
enable_language(RC)

find_package(Qt6 6.4 REQUIRED COMPONENTS Core Widgets Concurrent Network)
find_package(OpenSSL REQUIRED COMPONENTS SSL Crypto)
find_package(LibArchive REQUIRED)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

add_library(localpulse_core STATIC
    src/storage.cpp src/runtime.cpp src/operation_history.cpp src/log_archive.cpp src/managed_process.cpp src/maven.cpp src/maven_lock.cpp src/windows.cpp src/workspace.cpp src/nginx.cpp src/remote.cpp src/docker_monitor.cpp)
target_sources(localpulse_core PRIVATE src/update_release.cpp src/update_download.cpp)
target_include_directories(localpulse_core PUBLIC src)
target_compile_definitions(localpulse_core PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(localpulse_core PUBLIC Qt6::Core PRIVATE Qt6::Network OpenSSL::Crypto LibArchive::LibArchive advapi32 iphlpapi psapi shell32 ws2_32)

add_library(localpulse_ui STATIC src/window.cpp src/pages.cpp src/operation_page.cpp src/log_history_page.cpp src/nginx_page.cpp src/remote_page.cpp src/transfer_page.cpp src/command_editor.cpp src/docker_page.cpp)
target_sources(localpulse_ui PRIVATE src/update_dialog.cpp)
target_link_libraries(localpulse_ui PUBLIC localpulse_core Qt6::Widgets Qt6::Concurrent)
target_link_libraries(localpulse_ui PRIVATE Qt6::Network)
qt_add_executable(pmc WIN32 src/main.cpp assets/LocalPulse.rc)
qt_add_resources(pmc pmc_update_script PREFIX "/pmc-update" BASE installer FILES installer/Apply-Update.ps1)
configure_file(assets/version.h.in generated/pmc_build_version.h @ONLY)
configure_file(installer/Invoke-MavenDevelopment.ps1 Invoke-MavenDevelopment.ps1 COPYONLY)
configure_file(installer/Invoke-OfflineMavenInstall.ps1 Invoke-OfflineMavenInstall.ps1 COPYONLY)
configure_file(installer/guide/Invoke-OfflineMaven.ps1 Invoke-OfflineMaven.ps1 COPYONLY)
configure_file(installer/LocalBuildOffline.java LocalBuildOffline.java COPYONLY)
install(FILES installer/Invoke-MavenDevelopment.ps1 installer/LocalBuildOffline.java
    installer/Invoke-OfflineMavenInstall.ps1
    installer/guide/Invoke-OfflineMaven.ps1 DESTINATION .)
set_property(SOURCE assets/LocalPulse.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/assets/LocalPulse.ico"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/pmc_build_version.h")
target_include_directories(pmc PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/assets" "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(pmc PRIVATE localpulse_ui Qt6::Network)

install(TARGETS pmc RUNTIME_DEPENDENCY_SET localpulse_runtime RUNTIME DESTINATION .)
install(IMPORTED_RUNTIME_ARTIFACTS Qt6::QWindowsIntegrationPlugin
    RUNTIME_DEPENDENCY_SET localpulse_runtime
    RUNTIME DESTINATION platforms LIBRARY DESTINATION platforms)
install(IMPORTED_RUNTIME_ARTIFACTS Qt6::QTlsBackendOpenSSLPlugin
    RUNTIME_DEPENDENCY_SET localpulse_runtime
    RUNTIME DESTINATION tls LIBRARY DESTINATION tls)
get_filename_component(pmc_openssl_libdir "${OPENSSL_SSL_LIBRARY}" DIRECTORY)
file(GLOB pmc_openssl_runtime "${pmc_openssl_libdir}/../bin/libssl-*-x64.dll")
install(FILES ${pmc_openssl_runtime} DESTINATION .)
install(CODE [[
    if(POLICY CMP0207)
        cmake_policy(SET CMP0207 NEW)
    endif()
]])
install(RUNTIME_DEPENDENCY_SET localpulse_runtime
    DIRECTORIES "$<TARGET_FILE_DIR:Qt6::Core>"
    PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
    POST_EXCLUDE_REGEXES "[/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\]"
    RUNTIME DESTINATION . LIBRARY DESTINATION .)

include(CTest)
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test Network)
    add_executable(pmc_update_tests tests/update_tests.cpp)
    target_link_libraries(pmc_update_tests PRIVATE localpulse_core Qt6::Test Qt6::Network)
    add_test(NAME pmc.update COMMAND pmc_update_tests)
    add_executable(localpulse_fixture tests/fixture.cpp)
    target_link_libraries(localpulse_fixture PRIVATE localpulse_core Qt6::Network)
    add_executable(localpulse_tests tests/core_tests.cpp)
    target_link_libraries(localpulse_tests PRIVATE localpulse_core Qt6::Test Qt6::Network)
    add_dependencies(localpulse_tests localpulse_fixture)
    add_test(NAME localpulse.core COMMAND localpulse_tests persistence projectConfigMigration trashRecovery managedLifecycle managedLifecyclePolling managedHttpReadiness managedSurvivesRestart buildAndStartHistory
        observedListenerHasNoControl externalProcessTermination sharedPortOwnership windowsServiceConfiguration serialBatch
        configurationBackupAndConflict catalogTransfer interruptedCatalogTransfer environmentDrift localGit nginxLifecycle
        -o localpulse.core.txt,txt -o -,txt)
    set_tests_properties(localpulse.core PROPERTIES TIMEOUT 90)
    add_test(NAME localpulse.runtimes COMMAND localpulse_tests nativeTools dockerLifecycle
        -o localpulse.runtimes.txt,txt -o -,txt)
    set_tests_properties(localpulse.runtimes PROPERTIES TIMEOUT 140)
    add_executable(localpulse_ui_tests tests/ui_tests.cpp)
    target_link_libraries(localpulse_ui_tests PRIVATE localpulse_ui Qt6::Test Qt6::Network)
    target_compile_definitions(localpulse_ui_tests PRIVATE
        PMC_TEST_VERSION="${PROJECT_VERSION}"
        PMC_CONFIG_TRANSFER_SAMPLES="${CMAKE_CURRENT_SOURCE_DIR}/.agents/skills/pm-config/assets/examples"
        PMC_OBSERVE_SAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/installer/guide/examples/observe.json")
    add_dependencies(localpulse_ui_tests localpulse_fixture)
    add_test(NAME pmc.update-ui COMMAND localpulse_ui_tests updateDialog -platform windows
        -o pmc.update-ui.txt,txt -o -,txt)
    set_tests_properties(pmc.update-ui PROPERTIES TIMEOUT 25)
    add_test(NAME localpulse.ui COMMAND localpulse_ui_tests workflows projectBuildControls chooseMavenThreadsForBuild projectTabOverflow projectTrashDialog mysqlSwitch endExternalListener dockerDesktopControls -platform offscreen
        -o localpulse.ui.txt,txt -o -,txt)
    set_tests_properties(localpulse.ui PROPERTIES TIMEOUT 50)
    add_test(NAME pmc.docker-monitor COMMAND localpulse_ui_tests localDockerMonitoring -platform windows
        -o pmc.docker-monitor.txt,txt -o -,txt)
    set_tests_properties(pmc.docker-monitor PROPERTIES TIMEOUT 65)
    add_test(NAME localpulse.status COMMAND localpulse_ui_tests projectStatusIndicators -platform windows
        -o localpulse.status.txt,txt -o -,txt)
    set_tests_properties(localpulse.status PROPERTIES TIMEOUT 45)
    add_test(NAME localpulse.reload COMMAND localpulse_ui_tests reloadConfiguration reloadJunctionCommands reloadReadsLegacyWithoutMigration -platform windows
        -o localpulse.reload.txt,txt -o -,txt)
    set_tests_properties(localpulse.reload PROPERTIES TIMEOUT 65)
    add_test(NAME localpulse.tray COMMAND localpulse_ui_tests trayLifecycle -platform windows
        -o localpulse.tray.txt,txt -o -,txt)
    set_tests_properties(localpulse.tray PROPERTIES TIMEOUT 15)
    add_test(NAME pmc.config-transfer-ui COMMAND localpulse_ui_tests configurationTransfer -platform windows
        -o pmc.config-transfer-ui.txt,txt -o -,txt)
    set_tests_properties(pmc.config-transfer-ui PROPERTIES TIMEOUT 75)
    add_test(NAME pmc.maven-ui COMMAND localpulse_ui_tests mavenOptions -platform windows -o pmc.maven-ui.txt,txt -o -,txt)
    set_tests_properties(pmc.maven-ui PROPERTIES TIMEOUT 25)
    add_test(NAME pmc.maven COMMAND localpulse_tests mavenBuildsAndLocks -o pmc.maven.txt,txt -o -,txt)
    set_tests_properties(pmc.maven PROPERTIES TIMEOUT 45)
    add_test(NAME pmc.commands COMMAND localpulse_tests commandEditingAndRestart commandCancellation logPrivacy encodedLogs -o pmc.commands.txt,txt -o -,txt)
    set_tests_properties(pmc.commands PROPERTIES TIMEOUT 45)
    add_test(NAME pmc.command-editor COMMAND localpulse_ui_tests commandEditor -platform windows
        -o pmc.command-editor.txt,txt -o -,txt)
    set_tests_properties(pmc.command-editor PROPERTIES TIMEOUT 40)
    add_test(NAME pmc.operation-history COMMAND localpulse_ui_tests operationHistoryAndLogs -platform windows
        -o pmc.operation-history.txt,txt -o -,txt)
    set_tests_properties(pmc.operation-history PROPERTIES TIMEOUT 65)
    find_program(PMC_OPENSSL_EXECUTABLE openssl HINTS "${pmc_openssl_libdir}/../bin" REQUIRED)
    add_executable(pmc_remote_tests tests/remote_tests.cpp)
    target_link_libraries(pmc_remote_tests PRIVATE localpulse_ui Qt6::Test Qt6::Network)
    target_compile_definitions(pmc_remote_tests PRIVATE PMC_TEST_OPENSSL="${PMC_OPENSSL_EXECUTABLE}"
        PMC_TEST_UI_AUTOMATION="${CMAKE_CURRENT_SOURCE_DIR}/tests/invoke-pmc-control.ps1")
    add_dependencies(pmc_remote_tests localpulse_fixture)
    add_test(NAME pmc.remote COMMAND pmc_remote_tests nativeControls persistedTasks -platform windows
        -o pmc.remote.txt,txt -o -,txt)
    set_tests_properties(pmc.remote PROPERTIES TIMEOUT 120)
endif()
