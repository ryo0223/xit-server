# Standalone C tools (built when sources are present).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ts-recv.c" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/ts_recv.c")
    add_executable(ts-recv ts-recv.c ts_recv.c)
    target_compile_options(ts-recv PRIVATE ${XIT_WARN_FLAGS})
    install(TARGETS ts-recv RUNTIME DESTINATION bin)
endif()
