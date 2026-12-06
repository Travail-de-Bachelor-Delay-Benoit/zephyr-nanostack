if(CONFIG_NANOSTACK)

  set(PORT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/zephyr_port)

  # Instance privee de mbedTLS 3.6 : la Nanostack n'est pas compatible avec
  # mbedTLS 4.x fourni par Zephyr (EAP-TLS serait compile en stub).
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

  if(CONFIG_NANOSTACK_BRIDGE_RADIO)
    zephyr_library_sources(
      ${PORT_DIR}/source/zephyr_port.c
      ${PORT_DIR}/source/event_loop.c
      ${PORT_DIR}/source/bridge_l2_radio.c
    )
  elseif(CONFIG_NANOSTACK_BRIDGE_RADIO_DIRECT)
    zephyr_library_sources(
      ${PORT_DIR}/source/zephyr_port.c
      ${PORT_DIR}/source/event_loop.c
      ${PORT_DIR}/source/bridge_l2_radio_direct.c
    )
  else()
    zephyr_library_sources(
      ${PORT_DIR}/source/zephyr_port.c
      ${PORT_DIR}/source/event_loop.c
      ${PORT_DIR}/source/bridge_l2.c
    )
  endif()

  target_compile_options(zephyr_library_nanostack PRIVATE
    -include ${PORT_DIR}/include/glue.h
    -fcommon 
    -Wno-error=inline
  )

  add_library(mbed-nanostack-sal_stack INTERFACE)
  add_library(mbed-nanostack INTERFACE)
  add_library(mbed-coap INTERFACE)
  add_library(mbed-core INTERFACE)
  add_library(mbed-nanostack-libservice INTERFACE)
  add_library(mbed-nanostack-coap_service INTERFACE)
  add_library(mbed-nanostack-sal_stack-event_loop INTERFACE)

  zephyr_include_directories(
    include
    src/nanostack-libservice/mbed-client-libservice
    src/sal-stack-nanostack-eventloop/nanostack-event-loop
    src/sal-stack-nanostack/nanostack
    src/mbed-trace/include
    src/mbed-trace/include/mbed-trace
    src/nanostack-libservice
    src/coap-service/coap-service
    src/sal-stack-nanostack-eventloop/nanostack-event-loop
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
    src/sample.c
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