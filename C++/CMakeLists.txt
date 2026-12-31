option(ONEGEN_BUILD_TESTS "Build OneGen tests" ${PROJECT_IS_TOP_LEVEL})
option(ONEGEN_BUILD_PLAYGROUND_ADAPTER "Build the Playground GraphicsFrame adapter" OFF)
option(ONEGEN_BUILD_PLAYGROUND_PLUGIN "Build the Playground device plugin" OFF)

if(ONEGEN_BUILD_PLAYGROUND_PLUGIN)
  set(ONEGEN_BUILD_PLAYGROUND_ADAPTER ON)
endif()
if(PROJECT_NAME STREQUAL "OneGen" AND PROJECT_IS_TOP_LEVEL AND
    (ONEGEN_BUILD_PLAYGROUND_ADAPTER OR ONEGEN_BUILD_PLAYGROUND_PLUGIN))
  find_package(PlaygroundPluginSDK CONFIG REQUIRED)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../cmake")
include(FetchGenICam)

add_library(onegen
  OneGen.cpp
  OneGenCamera.cpp
  OneGenNode.cpp
  Internal/Gentl.cpp
  Internal/ModuleGuard.cpp
  Internal/XmlHttp.cpp
  Internal/Match.cpp
  Internal/OneGenDefaults.cpp
)
add_library(OneGen::OneGen ALIAS onegen)
target_compile_features(onegen PUBLIC cxx_std_20)
target_include_directories(onegen PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(onegen PUBLIC genicam::genicam)
if(WIN32)
  target_link_libraries(onegen PRIVATE winhttp)
else()
  find_package(CURL QUIET)
  if(CURL_FOUND)
    target_link_libraries(onegen PRIVATE CURL::libcurl)
    target_compile_definitions(onegen PRIVATE ONEGEN_HAVE_CURL=1)
  endif()
endif()
if(UNIX)
  target_link_libraries(onegen PRIVATE ${CMAKE_DL_LIBS})
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(onegen PUBLIC rt)
endif()

if(ONEGEN_BUILD_TESTS)
  add_library(FailingInitProducer SHARED Tests/FailingInitProducer.cpp)
  target_compile_features(FailingInitProducer PRIVATE cxx_std_20)
  target_include_directories(FailingInitProducer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(FailingInitProducer PRIVATE genicam::genicam)
  set_target_properties(FailingInitProducer PROPERTIES PREFIX "" SUFFIX ".cti")

  add_library(SyntheticGenTL SHARED Tests/SyntheticGenTL.cpp)
  target_compile_features(SyntheticGenTL PRIVATE cxx_std_20)
  target_include_directories(SyntheticGenTL PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(SyntheticGenTL PRIVATE genicam::genicam)
  # GCC's default STB_GNU_UNIQUE pins C++ shared objects in glibc so dlclose() becomes a no-op;
  # keep SyntheticGenTL unloadable for test_gentl_init on Linux.
  target_compile_options(SyntheticGenTL PRIVATE $<$<CXX_COMPILER_ID:GNU>:-fno-gnu-unique>)
  set_target_properties(SyntheticGenTL PROPERTIES
    PREFIX ""
    SUFFIX ".cti"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
  add_executable(test_gentl_init Tests/test_gentl_init.cpp)
  target_link_libraries(test_gentl_init PRIVATE onegen)
  add_dependencies(test_gentl_init FailingInitProducer SyntheticGenTL)
  add_test(NAME test_gentl_init COMMAND test_gentl_init
    $<TARGET_FILE:FailingInitProducer> $<TARGET_FILE:SyntheticGenTL> $<TARGET_FILE:GuardProbe>)
  target_compile_options(test_gentl_init PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)

  add_executable(test_open_query Tests/test_open_query.cpp)
  target_link_libraries(test_open_query PRIVATE onegen)
  add_test(NAME test_open_query COMMAND test_open_query)

  add_executable(test_node Tests/test_node.cpp)
  target_link_libraries(test_node PRIVATE onegen)
  add_test(NAME test_node COMMAND test_node)

  add_executable(test_pinned_acquisition Tests/test_pinned_acquisition.cpp)
  target_link_libraries(test_pinned_acquisition PRIVATE onegen)
  add_test(NAME test_pinned_acquisition COMMAND test_pinned_acquisition)
  add_test(NAME test_source_layout_metadata COMMAND test_pinned_acquisition --source-layout)

  add_executable(test_pixel_layout Tests/test_pixel_layout.cpp)
  target_link_libraries(test_pixel_layout PRIVATE onegen)
  add_test(NAME test_pixel_layout COMMAND test_pixel_layout)

  add_library(GuardProbe SHARED Tests/GuardProbe.cpp)
  add_dependencies(test_gentl_init GuardProbe)
  add_executable(test_module_guard Tests/test_module_guard.cpp)
  target_link_libraries(test_module_guard PRIVATE onegen ${CMAKE_DL_LIBS})
  add_dependencies(test_module_guard GuardProbe)
  if(MSVC)
    add_library(GuardDependency SHARED Tests/GuardDependency.cpp)
    set_target_properties(GuardDependency PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY $<1:${CMAKE_CURRENT_BINARY_DIR}/guard_dependency>)
    add_library(GuardDelayed SHARED Tests/GuardDelayed.cpp)
    set_target_properties(GuardDelayed PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY $<1:${CMAKE_CURRENT_BINARY_DIR}/guard_delayed>)
    target_link_libraries(GuardDelayed PRIVATE GuardDependency delayimp)
    target_link_options(GuardDelayed PRIVATE /DELAYLOAD:GuardDependency.dll)
    add_dependencies(test_module_guard GuardDelayed)
    add_test(NAME test_module_guard COMMAND test_module_guard $<TARGET_FILE:GuardProbe>
      $<TARGET_FILE:GuardDelayed> $<TARGET_FILE:GuardDependency>)
  else()
    add_test(NAME test_module_guard COMMAND test_module_guard $<TARGET_FILE:GuardProbe>)
  endif()
  foreach(_test test_open_query test_node test_pinned_acquisition
      test_pixel_layout test_module_guard)
    target_compile_options(${_test} PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
      $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
  endforeach()

  if(ONEGEN_GENICAM_RUNTIME_FILES)
    list(GET ONEGEN_GENICAM_RUNTIME_FILES 0 _onegen_core_runtime_file)
    get_filename_component(_onegen_core_runtime_dir "${_onegen_core_runtime_file}" DIRECTORY)
    set_tests_properties(test_open_query test_node test_gentl_init test_pinned_acquisition test_source_layout_metadata PROPERTIES ENVIRONMENT_MODIFICATION
      "PATH=path_list_prepend:${_onegen_core_runtime_dir}")
  endif()

  add_custom_target(check COMMAND test_open_query COMMAND test_node)
  if(WIN32 OR CURL_FOUND)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
      add_executable(test_xml_http Tests/test_xml_http.cpp)
      target_link_libraries(test_xml_http PRIVATE onegen)
      target_compile_options(test_xml_http PRIVATE
        $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
      add_test(NAME test_xml_http COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/Tests/test_xml_http.py" $<TARGET_FILE:test_xml_http>)
      set_tests_properties(test_xml_http PROPERTIES ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:${_onegen_core_runtime_dir}")
    endif()
  endif()
endif()

# Producer coordination: discovery, device leases and the pinned direct lease sink.
add_library(OneGenProducer STATIC
  Utility/Producer/DirectLeaseSink.cpp
  Utility/Producer/DirectLeaseSink.h
  Utility/Producer/ParameterTypes.h
  Utility/Producer/ProducerCoordinator.cpp
  Utility/Producer/ProducerCoordinator.h
  Utility/Producer/ProducerMessages.h)
add_library(OneGen::Producer ALIAS OneGenProducer)
target_include_directories(OneGenProducer PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/Utility/Producer")
target_link_libraries(OneGenProducer PUBLIC onegen)
if(ONEGEN_BUILD_TESTS)
  add_executable(test_direct_lease_sink Tests/test_direct_lease_sink.cpp)
  target_link_libraries(test_direct_lease_sink PRIVATE OneGen::Producer)
  add_test(NAME test_direct_lease_sink COMMAND test_direct_lease_sink)
  add_executable(test_producer Tests/test_producer.cpp)
  target_link_libraries(test_producer PRIVATE OneGen::Producer ${CMAKE_DL_LIBS})
  add_dependencies(test_producer SyntheticGenTL FailingInitProducer GuardProbe)
  add_test(NAME test_producer COMMAND test_producer
    $<TARGET_FILE:SyntheticGenTL> $<TARGET_FILE:FailingInitProducer> $<TARGET_FILE:GuardProbe>)
  add_executable(test_acquisition_stop Tests/test_acquisition_stop.cpp)
  target_link_libraries(test_acquisition_stop PRIVATE OneGen::Producer ${CMAKE_DL_LIBS})
  add_dependencies(test_acquisition_stop SyntheticGenTL)
  add_test(NAME test_acquisition_stop COMMAND test_acquisition_stop $<TARGET_FILE:SyntheticGenTL>)
  add_executable(test_camera_lost Tests/test_camera_lost.cpp)
  target_link_libraries(test_camera_lost PRIVATE OneGen::Producer ${CMAKE_DL_LIBS})
  add_dependencies(test_camera_lost SyntheticGenTL)
  add_test(NAME test_camera_lost COMMAND test_camera_lost $<TARGET_FILE:SyntheticGenTL>)
  add_executable(test_stream_selection Tests/test_stream_selection.cpp)
  target_link_libraries(test_stream_selection PRIVATE OneGen::Producer)
  add_dependencies(test_stream_selection SyntheticGenTL)
  add_test(NAME test_stream_selection COMMAND test_stream_selection $<TARGET_FILE:SyntheticGenTL>)
  add_executable(test_fixed_buffers Tests/test_fixed_buffers.cpp)
  target_link_libraries(test_fixed_buffers PRIVATE OneGen::Producer)
  add_dependencies(test_fixed_buffers SyntheticGenTL)
  add_test(NAME test_fixed_buffers COMMAND test_fixed_buffers $<TARGET_FILE:SyntheticGenTL>)
  add_executable(test_capture_facts Tests/test_capture_facts.cpp)
  target_link_libraries(test_capture_facts PRIVATE OneGen::Producer)
  add_dependencies(test_capture_facts SyntheticGenTL)
  foreach(_scenario M8 M16 ChunkImageDescriptor ChunkImageDeclared ChunkImageRangeShort ChunkNoImage)
    add_test(NAME test_capture_facts_${_scenario} COMMAND test_capture_facts
      $<TARGET_FILE:SyntheticGenTL> ${_scenario})
  endforeach()
  foreach(_test test_direct_lease_sink test_producer test_acquisition_stop test_camera_lost test_stream_selection
      test_fixed_buffers test_capture_facts)
    target_compile_options(${_test} PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
      $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
  endforeach()
  set_tests_properties(test_producer PROPERTIES TIMEOUT 300)
  set_tests_properties(test_acquisition_stop test_camera_lost test_stream_selection test_fixed_buffers
    test_capture_facts_M8 test_capture_facts_M16 test_capture_facts_ChunkImageDescriptor
    test_capture_facts_ChunkImageDeclared test_capture_facts_ChunkImageRangeShort
    test_capture_facts_ChunkNoImage PROPERTIES TIMEOUT 60)
  if(MSVC)
    foreach(_variant 1 2)
      add_library(ConflictDependency${_variant} SHARED Tests/ConflictDependency.cpp)
      target_compile_definitions(ConflictDependency${_variant} PRIVATE ONEGEN_CONFLICT_VALUE=${_variant})
      set_target_properties(ConflictDependency${_variant} PROPERTIES OUTPUT_NAME ConflictDependency
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/conflict${_variant}"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/conflict${_variant}")
      add_library(ConflictProducer${_variant} SHARED Tests/SyntheticGenTL.cpp)
      target_compile_features(ConflictProducer${_variant} PRIVATE cxx_std_20)
      target_compile_definitions(ConflictProducer${_variant} PRIVATE ONEGEN_CONFLICT_VALUE=${_variant})
      target_include_directories(ConflictProducer${_variant} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
      target_link_libraries(ConflictProducer${_variant} PRIVATE genicam::genicam ConflictDependency${_variant})
      set_target_properties(ConflictProducer${_variant} PROPERTIES PREFIX "" SUFFIX ".cti"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/conflict${_variant}")
    endforeach()
    add_executable(test_concurrent_producers Tests/test_concurrent_producers.cpp)
    target_link_libraries(test_concurrent_producers PRIVATE OneGen::Producer)
    target_compile_options(test_concurrent_producers PRIVATE /UNDEBUG)
    add_dependencies(test_concurrent_producers ConflictProducer1 ConflictProducer2)
    add_test(NAME test_concurrent_producers COMMAND test_concurrent_producers
      $<TARGET_FILE:ConflictProducer1> $<TARGET_FILE:ConflictProducer2>)
    set_tests_properties(test_concurrent_producers PROPERTIES TIMEOUT 30
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${_onegen_core_runtime_dir}")
  endif()

  if(ONEGEN_GENICAM_RUNTIME_FILES)
    set_tests_properties(test_producer test_acquisition_stop test_camera_lost test_stream_selection
      test_fixed_buffers test_capture_facts_M8 test_capture_facts_M16
      test_capture_facts_ChunkImageDescriptor test_capture_facts_ChunkImageDeclared
      test_capture_facts_ChunkImageRangeShort test_capture_facts_ChunkNoImage
      PROPERTIES ENVIRONMENT_MODIFICATION
      "PATH=path_list_prepend:${_onegen_core_runtime_dir}")
  endif()
endif()

if(ONEGEN_BUILD_TESTS OR ONEGEN_BUILD_PLAYGROUND_PLUGIN)
  find_package(Qt6 QUIET COMPONENTS Core)
endif()

if((ONEGEN_BUILD_TESTS OR ONEGEN_BUILD_PLAYGROUND_PLUGIN) AND Qt6_FOUND)
  if(ONEGEN_BUILD_PLAYGROUND_PLUGIN)
    find_package(Qt6 REQUIRED COMPONENTS Concurrent)
  endif()
  if(ONEGEN_BUILD_TESTS)
    add_executable(test_logging Tests/test_logging.cpp)
    target_link_libraries(test_logging PRIVATE onegen Qt6::Core)
    target_compile_options(test_logging PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
      $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
    add_test(NAME test_logging COMMAND test_logging)
    set_tests_properties(test_logging PROPERTIES ENVIRONMENT_MODIFICATION
      "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>;PATH=path_list_prepend:${_onegen_core_runtime_dir}")
  endif()
endif()

if(ONEGEN_BUILD_PLAYGROUND_ADAPTER)
  if(NOT TARGET GraphicsEngine::Contracts)
    message(FATAL_ERROR "ONEGEN_BUILD_PLAYGROUND_ADAPTER requires GraphicsEngine::Contracts")
  endif()
  add_library(OneGenPlaygroundAdapter STATIC
    Utility/PlaygroundAdapter/OneGenGraphicsFrameAdapter.cpp)
  add_library(OneGen::PlaygroundAdapter ALIAS OneGenPlaygroundAdapter)
  target_include_directories(OneGenPlaygroundAdapter PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/Utility/PlaygroundAdapter")
  target_link_libraries(OneGenPlaygroundAdapter PUBLIC onegen GraphicsEngine::Contracts)

  if(ONEGEN_BUILD_TESTS)
    add_executable(onegen_graphics_frame_adapter_test
      Utility/PlaygroundAdapter/Tests/GraphicsFrameAdapterTest.cpp)
    target_link_libraries(onegen_graphics_frame_adapter_test PRIVATE OneGen::PlaygroundAdapter)
    target_compile_options(onegen_graphics_frame_adapter_test PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
      $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
    add_test(NAME onegen_graphics_frame_adapter_test COMMAND onegen_graphics_frame_adapter_test)
    add_test(NAME onegen_canonical_source_views COMMAND onegen_graphics_frame_adapter_test --canonical-source-views)
    if(ONEGEN_GENICAM_RUNTIME_FILES)
      set_tests_properties(onegen_graphics_frame_adapter_test onegen_canonical_source_views
        PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${_onegen_core_runtime_dir}")
    endif()
    add_executable(test_plugin_capture Tests/test_plugin_capture.cpp)
    target_link_libraries(test_plugin_capture PRIVATE OneGen::PlaygroundAdapter OneGen::Producer)
    add_dependencies(test_plugin_capture SyntheticGenTL)
    target_compile_options(test_plugin_capture PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
      $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
    foreach(_scenario ChunkImageDescriptor ChunkImageDeclared ChunkImageRangeShort ChunkNoImage)
      add_test(NAME test_plugin_capture_${_scenario} COMMAND test_plugin_capture
        $<TARGET_FILE:SyntheticGenTL> ${_scenario})
      if(ONEGEN_GENICAM_RUNTIME_FILES)
        set_tests_properties(test_plugin_capture_${_scenario} PROPERTIES ENVIRONMENT_MODIFICATION
          "PATH=path_list_prepend:${_onegen_core_runtime_dir}")
      endif()
    endforeach()
    set_tests_properties(test_plugin_capture_ChunkImageDescriptor test_plugin_capture_ChunkImageDeclared
      test_plugin_capture_ChunkImageRangeShort test_plugin_capture_ChunkNoImage PROPERTIES TIMEOUT 60
      ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  endif()
  message(STATUS "[OneGen] OneGen::PlaygroundAdapter enabled.")
endif()

if(ONEGEN_BUILD_PLAYGROUND_PLUGIN)
  find_package(PlaygroundPluginSDK CONFIG REQUIRED)
  if(ONEGEN_GENICAM_RUNTIME_FILES)
    # The license, its notice, and the licenses that the notice lists for the third-party code in
    # the libraries of the package.
    foreach(_onegen_license License_ReadMe.txt GenICam_License.pdf MIT_License.txt expat-COPYING.txt
        genx-LICENSE.txt miniz_LICENSE.txt xxhash_License.txt)
      if(NOT "${ONEGEN_GENICAM_LICENSE_FILES};" MATCHES "/${_onegen_license};")
        message(FATAL_ERROR "The GenICam runtime has no ${_onegen_license}, and the plugin package may not contain "
          "its libraries without it. Set ONEGEN_GENICAM_RUNTIME_ROOT to the complete extracted runtime archive.")
      endif()
    endforeach()
  endif()
  playground_add_device_plugin(OneGenPlugin
    ID onegen
    NAME "GenICam"
    SUBTITLE "GenTL / GenApi"
    VERSION 0.5.0
    DESCRIPTION "Discover devices through GenTL producers, edit GenApi features, and acquire image and multipart data."
    SOURCES Utility/PlaygroundAdapter/Plugin/OneGenDevicePlugin.cpp
    LIBRARIES OneGen::PlaygroundAdapter OneGen::Producer
    RUNTIME_FILES ${ONEGEN_GENICAM_RUNTIME_FILES} ${ONEGEN_GENICAM_LICENSE_FILES}
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/Utility/PlaygroundAdapter/Package/icon.png"
    SUPPORTS_3D
    GENTL_PRODUCERS)

  if(ONEGEN_BUILD_TESTS)
    find_package(Qt6 REQUIRED COMPONENTS Core)
    add_executable(test_plugin_devices
      Tests/test_plugin_devices.cpp
      Utility/PlaygroundAdapter/Plugin/OneGenDevicePlugin.cpp)
    target_include_directories(test_plugin_devices PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/Utility/PlaygroundAdapter/Plugin")
    target_link_libraries(test_plugin_devices PRIVATE
      OneGen::PlaygroundAdapter OneGen::Producer Playground::DevicePluginSDK
      OneGenPluginPlaygroundRuntime Qt6::Core ${CMAKE_DL_LIBS})
    add_dependencies(test_plugin_devices OneGenPlugin SyntheticGenTL FailingInitProducer GuardProbe)
    add_test(NAME test_plugin_devices COMMAND test_plugin_devices
      $<TARGET_FILE:SyntheticGenTL> $<TARGET_FILE:FailingInitProducer> $<TARGET_FILE:GuardProbe>)
    set_tests_properties(test_plugin_devices PROPERTIES TIMEOUT 120
      ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    add_test(NAME test_plugin_devices_gev COMMAND test_plugin_devices
      $<TARGET_FILE:SyntheticGenTL> $<TARGET_FILE:FailingInitProducer> $<TARGET_FILE:GuardProbe>)
    set_tests_properties(test_plugin_devices_gev PROPERTIES TIMEOUT 120
      ENVIRONMENT "QT_QPA_PLATFORM=offscreen;ONEGEN_SYNTHETIC_INTERFACE_TYPE=GEV")
    if(ONEGEN_GENICAM_RUNTIME_FILES)
      list(GET ONEGEN_GENICAM_RUNTIME_FILES 0 _onegen_core_runtime_file)
      get_filename_component(_onegen_core_runtime_dir "${_onegen_core_runtime_file}" DIRECTORY)
      set_tests_properties(test_plugin_devices test_plugin_devices_gev PROPERTIES ENVIRONMENT_MODIFICATION
        "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>;PATH=path_list_prepend:${_onegen_core_runtime_dir}")
    endif()
    target_compile_options(test_plugin_devices PRIVATE
      $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
      $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>)
  endif()
endif()
