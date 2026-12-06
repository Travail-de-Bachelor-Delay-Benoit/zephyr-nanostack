# SPDX-License-Identifier: MIT

if(CONFIG_NANOSTACK)

  set(PORT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/zephyr_port)

  # Private mbedTLS 3.6 instance: the Nanostack is not compatible with the
  # mbedTLS 4.x shipped with Zephyr (EAP-TLS would be built as a stub).
  set(NANOSTACK_MBEDTLS_DIR ${ZEPHYR_BASE}/../modules/crypto/mbedtls-3.6)
  file(GLOB NANOSTACK_MBEDTLS_SOURCES ${NANOSTACK_MBEDTLS_DIR}/library/*.c)
  zephyr_library_named(nanostack_mbedtls)
  zephyr_library_sources(
    ${NANOSTACK_MBEDTLS_SOURCES}
    ${PORT_DIR}/mbedtls/nanostack_mbedtls_entropy.c
  )
  zephyr_library_include_directories(${NANOSTACK_MBEDTLS_DIR}/library)
  zephyr_include_directories(
    ${NANOSTACK_MBEDTLS_DIR}/include
    ${PORT_DIR}/mbedtls
  )
  zephyr_compile_definitions(MBEDTLS_CONFIG_FILE="nanostack_mbedtls_config.h")

  zephyr_library_named(zephyr_library_nanostack)
  zephyr_library_link_libraries(nanostack_mbedtls)

  zephyr_library_include_directories(
    src/sal-stack-nanostack/nanostack
    ${PORT_DIR}/include
  )

  # Zephyr port: OS abstraction layer, event loop, traces and the selected L2 bridge
  zephyr_library_sources(
    ${PORT_DIR}/source/zephyr_port.c
    ${PORT_DIR}/source/event_loop.c
    ${PORT_DIR}/source/nanostack_trace.c
  )
  zephyr_library_sources_ifdef(CONFIG_NANOSTACK_BRIDGE_ETHERNET
    ${PORT_DIR}/source/bridge_l2.c
  )
  zephyr_library_sources_ifdef(CONFIG_NANOSTACK_BRIDGE_RADIO
    ${PORT_DIR}/source/bridge_l2_radio.c
  )

  # glue.h is force-included in every source file of the library (see the
  # header for the reason). The other flags are needed to build the
  # Nanostack sources with the Zephyr toolchain.
  target_compile_options(zephyr_library_nanostack PRIVATE
    -include ${PORT_DIR}/include/glue.h
    -fcommon
    -Wno-error=inline
  )

  # Targets expected by the Mbed OS CMake files of the Nanostack components.
  # Their sources and include directories are added to the library below.
  add_library(mbed-nanostack-sal_stack INTERFACE)
  add_library(mbed-nanostack INTERFACE)
  add_library(mbed-coap INTERFACE)
  add_library(mbed-core INTERFACE)
  add_library(mbed-nanostack-libservice INTERFACE)
  add_library(mbed-nanostack-coap_service INTERFACE)
  add_library(mbed-nanostack-sal_stack-event_loop INTERFACE)

  zephyr_include_directories(
    src/nanostack-libservice/mbed-client-libservice
    src/sal-stack-nanostack-eventloop/nanostack-event-loop
    src/sal-stack-nanostack/nanostack
    src/mbed-trace/include
    src/mbed-trace/include/mbed-trace
    src/nanostack-libservice
    src/coap-service/coap-service
    zephyr_port/include
  )

  add_subdirectory(src/sal-stack-nanostack)
  add_subdirectory(src/mbed-coap)
  add_subdirectory(src/mbed-trace)
  add_subdirectory(src/nanostack-libservice)
  add_subdirectory(src/coap-service)
  add_subdirectory(src/sal-stack-nanostack-eventloop)

  zephyr_library_sources(
    $<TARGET_PROPERTY:mbed-coap,INTERFACE_SOURCES>
    $<TARGET_PROPERTY:mbed-nanostack-sal_stack,INTERFACE_SOURCES>
    $<TARGET_PROPERTY:mbed-core,INTERFACE_SOURCES>
    $<TARGET_PROPERTY:mbed-nanostack-libservice,INTERFACE_SOURCES>
    $<TARGET_PROPERTY:mbed-nanostack-coap_service,INTERFACE_SOURCES>
    $<TARGET_PROPERTY:mbed-nanostack-sal_stack-event_loop,INTERFACE_SOURCES>
  )
  zephyr_library_include_directories(
    $<TARGET_PROPERTY:mbed-coap,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:mbed-nanostack-sal_stack,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:mbed-core,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:mbed-nanostack-libservice,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:mbed-nanostack-coap_service,INTERFACE_INCLUDE_DIRECTORIES>
    $<TARGET_PROPERTY:mbed-nanostack-sal_stack-event_loop,INTERFACE_INCLUDE_DIRECTORIES>
  )

  zephyr_library_compile_definitions(
    MBED_CONF_NANOSTACK_LIBSERVICE_PRESENT=1
    MBED_CONF_MBED_TRACE_FEA_IPV6=1
    MBED_CONF_MBED_TRACE_ENABLE=1
    MBED_TRACE_FILTER_LENGTH=64
  )

endif()
