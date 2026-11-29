get_filename_component(GOGO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../../.." ABSOLUTE)
file(GLOB VM_SRCS "${GOGO_ROOT}/runtime/vm/*.c" "${GOGO_ROOT}/runtime/floatlib/*.c")
list(FILTER VM_SRCS EXCLUDE REGEX "/check32\\.c$")
idf_component_register(
    SRCS test_host_esp.c "${GOGO_ROOT}/runtime/vm/test/test_main.c"
         "${GOGO_ROOT}/runtime/dist/test/test_failure.c"
         "${GOGO_ROOT}/runtime/dist/hmac.c"
         "${GOGO_ROOT}/runtime/stream/stream.c" ${VM_SRCS}
    INCLUDE_DIRS "${GOGO_ROOT}/runtime/vm" "${GOGO_ROOT}/runtime/vm/test"
                 "${GOGO_ROOT}/runtime/stream" "${GOGO_ROOT}/runtime/dist"
    PRIV_REQUIRES esp_timer esp_system
    # TEST registrations live in constructors with no external references.
    WHOLE_ARCHIVE)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    GOGO_DEFAULT_MAX_WORDS=4096u GOGO_TABLE_CAP=1024u
    GOGO_MAX_PORTS=16u GOGO_EVQ_CAP=64u GOGO_ARENA_BYTES=163840u)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)
