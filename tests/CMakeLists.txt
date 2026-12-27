qt_add_executable(tests_utilities
  TestUtilities.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/ArchiveExtractor.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/ArchiveExtractor.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/PakFileReader.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/PakFileReader.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/Rar5StoredCrc.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/Rar5StoredCrc.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/ModManifestReader.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/ModManifestReader.cpp
  ${CMAKE_SOURCE_DIR}/src/core/models/ModInfo.h
  ${CMAKE_SOURCE_DIR}/src/core/models/ModInfo.cpp
  ${CMAKE_SOURCE_DIR}/src/core/managers/ModManager.h
  ${CMAKE_SOURCE_DIR}/src/core/managers/ModManager.cpp
  ${CMAKE_SOURCE_DIR}/src/core/managers/ProfileManager.h
  ${CMAKE_SOURCE_DIR}/src/core/managers/ProfileManager.cpp
  ${CMAKE_SOURCE_DIR}/src/core/models/ProfileInfo.h
  ${CMAKE_SOURCE_DIR}/src/core/models/ProfileInfo.cpp
  ${CMAKE_SOURCE_DIR}/src/core/models/NexusFileInfo.h
  ${CMAKE_SOURCE_DIR}/src/core/models/NexusFileInfo.cpp
  ${CMAKE_SOURCE_DIR}/src/core/models/ItchUploadInfo.h
  ${CMAKE_SOURCE_DIR}/src/core/models/ItchUploadInfo.cpp
  ${CMAKE_SOURCE_DIR}/src/core/api/NexusModsClient.h
  ${CMAKE_SOURCE_DIR}/src/core/api/NexusModsClient.cpp
  ${CMAKE_SOURCE_DIR}/src/core/api/FileDownload.h
  ${CMAKE_SOURCE_DIR}/src/core/api/FileDownload.cpp
  ${CMAKE_SOURCE_DIR}/src/core/api/ItchClient.h
  ${CMAKE_SOURCE_DIR}/src/core/api/ItchClient.cpp
  ${CMAKE_SOURCE_DIR}/src/core/services/ModUpdateService.h
  ${CMAKE_SOURCE_DIR}/src/core/services/ModUpdateService.cpp
  ${CMAKE_SOURCE_DIR}/src/core/services/ItchModUpdateService.h
  ${CMAKE_SOURCE_DIR}/src/core/services/ItchModUpdateService.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/UpdateArchiveExtractor.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/UpdateArchiveExtractor.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/UpdateCleanup.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/UpdateCleanup.cpp
  ${CMAKE_SOURCE_DIR}/src/core/services/ModConflictDetector.h
  ${CMAKE_SOURCE_DIR}/src/core/services/ModConflictDetector.cpp
  ${CMAKE_SOURCE_DIR}/src/core/services/UpdaterService.h
  ${CMAKE_SOURCE_DIR}/src/core/services/UpdaterService.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/NexusUrlParser.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/NexusUrlParser.cpp
)

target_include_directories(tests_utilities
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/updater
)

target_compile_definitions(tests_utilities
  PRIVATE
    LIBARCHIVE_STATIC
    TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)

target_link_libraries(tests_utilities
  PRIVATE
    Qt6::Test
    Qt6::Network
    Qt6::Concurrent
    LibArchive::LibArchive
)

add_test(NAME tests_utilities COMMAND tests_utilities)

if(WIN32)
  foreach(QT_TEST_TARGET
          Qt6::Core
          Qt6::Test
          Qt6::Network
          Qt6::Concurrent)
    add_custom_command(TARGET tests_utilities POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:${QT_TEST_TARGET}>
        $<TARGET_FILE_DIR:tests_utilities>
      COMMENT "Copying $<TARGET_FILE_NAME:${QT_TEST_TARGET}> for tests_utilities"
    )
  endforeach()
endif()

qt_add_executable(tests_mod_manifest
  TestModManifest.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/PakFileReader.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/PakFileReader.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/ModManifestReader.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/ModManifestReader.cpp
)

target_include_directories(tests_mod_manifest
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(tests_mod_manifest
  PRIVATE
    Qt6::Test
)

add_test(NAME tests_mod_manifest COMMAND tests_mod_manifest)

if(WIN32)
  foreach(QT_TEST_TARGET Qt6::Core Qt6::Test)
    add_custom_command(TARGET tests_mod_manifest POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:${QT_TEST_TARGET}>
        $<TARGET_FILE_DIR:tests_mod_manifest>
      COMMENT "Copying $<TARGET_FILE_NAME:${QT_TEST_TARGET}> for tests_mod_manifest"
    )
  endforeach()
endif()

qt_add_executable(tests_ts_translator
  TestTsTranslator.cpp
  ${CMAKE_SOURCE_DIR}/src/core/utils/TsTranslator.h
  ${CMAKE_SOURCE_DIR}/src/core/utils/TsTranslator.cpp
)

target_include_directories(tests_ts_translator
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(tests_ts_translator
  PRIVATE
    Qt6::Test
)

add_test(NAME tests_ts_translator COMMAND tests_ts_translator)

if(WIN32)
  foreach(QT_TEST_TARGET Qt6::Core Qt6::Test)
    add_custom_command(TARGET tests_ts_translator POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:${QT_TEST_TARGET}>
        $<TARGET_FILE_DIR:tests_ts_translator>
      COMMENT "Copying $<TARGET_FILE_NAME:${QT_TEST_TARGET}> for tests_ts_translator"
    )
  endforeach()
endif()

add_test(
  NAME ui_smoke
  COMMAND $<TARGET_FILE:TrenchKit> --smoke-test
)

if(WIN32)
  set_tests_properties(ui_smoke PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows")
else()
  set_tests_properties(ui_smoke PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
