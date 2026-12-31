# Shared by both supported CMake entry points. The playback and processing core is
# Windows-specific; ImGui itself uses the GLFW platform and OpenGL 3 backends.
if(NOT WIN32)
	message(FATAL_ERROR "SAFC_BUILD_IMGUI currently requires Windows")
endif()

find_package(imgui CONFIG REQUIRED)
find_package(glfw3 CONFIG REQUIRED)
find_package(OpenGL REQUIRED)

add_library(safc_imgui_core STATIC
	folded_theme.cpp
	birthday_notification.cpp
	window_icon.cpp
	update_service.cpp
	playback_session.cpp
	video_export_panel.cpp
	editor_panel.cpp
	meta_event_editor.cpp
	analysis_panel.cpp
	diagnostics_panel.cpp
	mapping_panel.cpp
	preferences.cpp
	project_session.cpp
	project_panel.cpp
	cli.cpp
	../JSON/JSON.cpp
	../JSON/JSONValue.cpp
	../app/project_model.cpp
	../SAFC_InnerModules/midi_editor.cpp
	../SAFC_InnerModules/midi_editor_notes.cpp
	../SAFC_InnerModules/midi_editor_events.cpp
	../SAFC_InnerModules/midi_editor_io.cpp
	../SAFC_InnerModules/midi_editor_playback.cpp
	../SAFC_InnerModules/midi_editor_tools.cpp
	../SAFC_InnerModules/midi_patterns.cpp
	../SAFC_InnerModules/midi_pattern_comparison.cpp
	../SAFC_InnerModules/midi_pattern_events.cpp
	../SAFC_InnerModules/midi_pattern_codec.cpp
	../SAFC_InnerModules/safor.cpp
	../SAFC_InnerModules/midi_diagnostics.cpp
	../SAFC_InnerModules/compressed_midi_event_source.cpp
	../SAFC_InnerModules/prepared_midi_event_source.cpp
	../SAFC_InnerModules/simple_player_video_export.cpp
	../SAFC_InnerModules/syncore_output.cpp)
target_include_directories(safc_imgui_core PUBLIC
	"${CMAKE_CURRENT_SOURCE_DIR}/.."
	"${CMAKE_CURRENT_SOURCE_DIR}/../../utility/include")
target_compile_features(safc_imgui_core PUBLIC cxx_std_23)
target_compile_definitions(safc_imgui_core PUBLIC UNICODE _UNICODE)
target_link_libraries(safc_imgui_core PUBLIC
	imgui::imgui glfw OpenGL::GL
	Boost::headers zstd::libzstd
	LibArchive::LibArchive comdlg32 shell32 ole32 winmm advapi32
	mfplat mfreadwrite mfuuid mf propsys winhttp version)
# Compile the frontend entry point and existing icon/version resource once.
# SAFC is the default application; SAFCImGui retains the preview target and path
# for existing users, scripts, and captures. Both execute the identical frontend.
add_library(safc_imgui_entry OBJECT main.cpp ../_SAFC_.rc)
target_link_libraries(safc_imgui_entry PRIVATE safc_imgui_core)
# GUI launches must not create a terminal before the entry point runs.
# CLI and smoke modes attach to an existing parent console when needed.
add_executable(SAFC WIN32 $<TARGET_OBJECTS:safc_imgui_entry>)
target_link_libraries(SAFC PRIVATE safc_imgui_core)
set_target_properties(SAFC PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
add_executable(SAFCImGui WIN32 $<TARGET_OBJECTS:safc_imgui_entry>)
target_link_libraries(SAFCImGui PRIVATE safc_imgui_core)

if(MSVC)
	target_compile_options(safc_imgui_core PUBLIC /permissive /EHsc)
endif()

if(TARGET safsyn-windows)
	target_link_libraries(safc_imgui_core PUBLIC safsyn-windows)
	target_compile_definitions(safc_imgui_core PUBLIC SAFC_WITH_SYNCORE=1)
endif()

option(SAFC_BUILD_VISUAL_BENCHMARKS "Build player/editor CPU benchmarks" OFF)
if(SAFC_BUILD_VISUAL_BENCHMARKS)
	add_executable(safc-visual-benchmark ../tests/visual_performance_benchmark.cpp)
	target_link_libraries(safc-visual-benchmark PRIVATE safc_imgui_core)
	add_executable(safc-editor-load-benchmark ../tests/editor_load_benchmark.cpp)
	target_link_libraries(safc-editor-load-benchmark PRIVATE safc_imgui_core)
	add_executable(safc-midi-pattern-benchmark ../tests/midi_pattern_benchmark.cpp)
	target_link_libraries(safc-midi-pattern-benchmark PRIVATE safc_imgui_core)
endif()

if(BUILD_TESTING)
	add_executable(safc-visual-algorithms-tests ../tests/visual_algorithms_tests.cpp)
	target_link_libraries(safc-visual-algorithms-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-visual-algorithms COMMAND safc-visual-algorithms-tests)
	set_tests_properties(safc-visual-algorithms PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-birthday-tests ../tests/imgui_birthday_tests.cpp)
	target_link_libraries(safc-imgui-birthday-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-birthday COMMAND safc-imgui-birthday-tests)
	set_tests_properties(safc-imgui-birthday PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-update-tests ../tests/imgui_update_tests.cpp ../_SAFC_.rc)
	target_link_libraries(safc-imgui-update-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-update COMMAND safc-imgui-update-tests)
	set_tests_properties(safc-imgui-update PROPERTIES TIMEOUT 60)
	add_executable(safc-imgui-update-preferences-tests ../tests/imgui_update_preferences_tests.cpp)
	target_link_libraries(safc-imgui-update-preferences-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-update-preferences COMMAND safc-imgui-update-preferences-tests)
	set_tests_properties(safc-imgui-update-preferences PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-window-icon-tests ../tests/imgui_window_icon_tests.cpp ../_SAFC_.rc)
	target_link_libraries(safc-imgui-window-icon-tests PRIVATE safc_imgui_core)
	add_dependencies(safc-imgui-window-icon-tests SAFC SAFCImGui)
	add_test(NAME safc-imgui-window-icon COMMAND safc-imgui-window-icon-tests "$<TARGET_FILE:SAFC>" "$<TARGET_FILE:SAFCImGui>")
	set_tests_properties(safc-imgui-window-icon PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-key-map-tests ../tests/imgui_key_map_tests.cpp)
	target_link_libraries(safc-imgui-key-map-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-key-map COMMAND safc-imgui-key-map-tests)
	set_tests_properties(safc-imgui-key-map PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-mapping-layout-tests ../tests/imgui_mapping_layout_tests.cpp)
	target_link_libraries(safc-imgui-mapping-layout-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-mapping-layout COMMAND safc-imgui-mapping-layout-tests)
	set_tests_properties(safc-imgui-mapping-layout PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-mapping-id-tests ../tests/imgui_mapping_ids_tests.cpp)
	target_link_libraries(safc-imgui-mapping-id-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-mapping-ids COMMAND safc-imgui-mapping-id-tests)
	set_tests_properties(safc-imgui-mapping-ids PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-widget-ids-tests ../tests/imgui_widget_ids_tests.cpp)
	target_link_libraries(safc-imgui-widget-ids-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-widget-ids COMMAND safc-imgui-widget-ids-tests)
	set_tests_properties(safc-imgui-widget-ids PROPERTIES TIMEOUT 30)
	add_executable(safc-imgui-cli-tests cli_regression.cpp)
	target_link_libraries(safc-imgui-cli-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-cli COMMAND safc-imgui-cli-tests
		"${CMAKE_CURRENT_BINARY_DIR}/cli-regression-output")
	set_tests_properties(safc-imgui-cli PROPERTIES TIMEOUT 60)
	add_executable(safc-safor-tests ../tests/safor_tests.cpp)
	target_link_libraries(safc-safor-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-safor COMMAND safc-safor-tests "${CMAKE_CURRENT_BINARY_DIR}/safor-test-data")
	set_tests_properties(safc-safor PROPERTIES TIMEOUT 45)
	add_executable(safc-imgui-editor-tests ../tests/imgui_editor_regression.cpp)
	target_link_libraries(safc-imgui-editor-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-editor COMMAND safc-imgui-editor-tests)
	set_tests_properties(safc-imgui-editor PROPERTIES TIMEOUT 60)
	add_executable(safc-midi-pattern-tests ../tests/midi_pattern_tests.cpp)
	target_link_libraries(safc-midi-pattern-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-midi-patterns COMMAND safc-midi-pattern-tests)
	set_tests_properties(safc-midi-patterns PROPERTIES TIMEOUT 60)
	add_executable(safc-imgui-analysis-tests analysis_mapping_regression.cpp)
	target_link_libraries(safc-imgui-analysis-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-analysis COMMAND safc-imgui-analysis-tests
		"${CMAKE_CURRENT_BINARY_DIR}/analysis-regression-output")
	set_tests_properties(safc-imgui-analysis PROPERTIES TIMEOUT 45)
	add_executable(safc-imgui-playback-tests ../tests/imgui_playback_tests.cpp)
	target_link_libraries(safc-imgui-playback-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-playback COMMAND safc-imgui-playback-tests)
	set_tests_properties(safc-imgui-playback PROPERTIES TIMEOUT 60)
	add_executable(safc-imgui-piano-render-tests ../tests/imgui_piano_render_tests.cpp)
	target_link_libraries(safc-imgui-piano-render-tests PRIVATE safc_imgui_core)
	add_test(NAME safc-imgui-piano-render COMMAND safc-imgui-piano-render-tests)
	set_tests_properties(safc-imgui-piano-render PROPERTIES TIMEOUT 30)
	add_test(NAME safc-imgui-smoke COMMAND SAFCImGui --smoke
		"${CMAKE_CURRENT_BINARY_DIR}/imgui-smoke.bmp")
	set_tests_properties(safc-imgui-smoke PROPERTIES TIMEOUT 45)
	add_test(NAME safc-imgui-workflows COMMAND SAFCImGui --workflow-smoke
		"${CMAKE_CURRENT_BINARY_DIR}/workflows.bmp")
	set_tests_properties(safc-imgui-workflows PROPERTIES TIMEOUT 60)
endif()
