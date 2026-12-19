add_executable(m2a_probe
    m2a_probe.c
)

target_include_directories(m2a_probe
    PRIVATE
        "${CMAKE_SOURCE_DIR}/include"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/tests/common"
)

target_link_libraries(m2a_probe
    PRIVATE
        m2a_core
        m2a_hw_common
        m2a_hw_dispatch
        m2a_transport_ios
        m2a_test_common
        Threads::Threads
)

if(M2A_ENABLE_FAKE_TRANSPORT)
    target_compile_definitions(m2a_probe PRIVATE M2A_HAS_FAKE_TRANSPORT=1)
    target_link_libraries(m2a_probe PRIVATE m2a_transport_fake)
endif()

if(M2A_ENABLE_COMPILER)
    target_compile_definitions(m2a_probe PRIVATE M2A_ENABLE_COMPILER=1)
    target_link_libraries(m2a_probe PRIVATE m2a_compiler m2a_air)
endif()

m2a_apply_c11_flags(m2a_probe)
