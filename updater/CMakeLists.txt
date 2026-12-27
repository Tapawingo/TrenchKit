add_executable(updater
  main.cpp
)

set_target_properties(updater PROPERTIES
  AUTOMOC OFF
  AUTOUIC OFF
  AUTORCC OFF
  OUTPUT_NAME TrenchKitUpdater
)

target_compile_features(updater PRIVATE cxx_std_20)

# It runs as a copy in the temp folder, where the runtime DLLs next to the app are not found.
set_property(TARGET updater PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
