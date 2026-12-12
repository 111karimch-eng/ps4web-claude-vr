# Added into the chiaki-ng tree (see workflow). Builds ps4web.exe on top of libchiaki.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/index.html" PS4WEB_INDEX_HTML)
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/index_html.h.in" "${CMAKE_CURRENT_BINARY_DIR}/index_html.h" @ONLY)

add_executable(ps4web main.cpp)
target_include_directories(ps4web PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(ps4web PRIVATE cxx_std_17)
target_link_libraries(ps4web chiaki-lib)
if(WIN32)
	target_compile_definitions(ps4web PRIVATE _WIN32_WINNT=0x0A00)
	target_link_libraries(ps4web ws2_32)
endif()
