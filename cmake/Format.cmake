find_program(CLANG_FORMAT_EXECUTABLE NAMES clang-format)
if(NOT CLANG_FORMAT_EXECUTABLE)
  message(FATAL_ERROR "clang-format is required by the Format workflow")
endif()

add_custom_target(format
  COMMAND find . -path ./external -prune -o
                 -path ./build -prune -o
                 -type f "(" -iname "*.hpp" -o -iname "*.cpp" ")"
                 -exec "${CLANG_FORMAT_EXECUTABLE}" -i --style=file "{}" +
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
  VERBATIM
)
