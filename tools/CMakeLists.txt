# Developer tools.

# shader_tool: disassembles console shader code and reports statistics over shader dumps.
# The shader library logs through common/log (the IR reports builder errors there).
add_executable(shader_tool shader_tool.cpp ${PROJECT_SOURCE_DIR}/src/common/log.cpp)
target_link_libraries(shader_tool PRIVATE sludge_shader sludge_options)
