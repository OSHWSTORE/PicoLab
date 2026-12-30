# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
list(APPEND PICO_BOARD_HEADER_DIRS "${CMAKE_CURRENT_LIST_DIR}")
set(PICO_BOARD picolab CACHE STRING "Board type")

cmake_minimum_required(VERSION 3.13)

# Initialize the SDK
include(pico_sdk_import.cmake)

if (NOT PICO_TINYUSB_PATH)
    if (DEFINED ENV{PICO_TINYUSB_PATH})
        set(PICO_TINYUSB_PATH "$ENV{PICO_TINYUSB_PATH}")
    else()
        set(PICO_TINYUSB_PATH "${CMAKE_CURRENT_LIST_DIR}/third_party/tinyusb")
    endif()
endif()
set(PICO_TINYUSB_PATH "${PICO_TINYUSB_PATH}" CACHE PATH "Path to TinyUSB")

project(pico_lab)
pico_sdk_init()

# Let the SDK status LED source consume the same hardware macros as the application.
set_property(SOURCE
    ${PICO_SDK_PATH}/src/rp2_common/pico_status_led/status_led.c
    APPEND PROPERTY COMPILE_OPTIONS
    "-include" "${CMAKE_CURRENT_LIST_DIR}/board_config.h"
)

# Define our executable and its source files
add_executable(
    pico_lab
    main.c
    agent_api.c
    agent_http.c
    agent_watch.c
    json.c
    usb_descriptors.c
    debug_probe.c
    third_party/cmsis-dap/DAP.c
    third_party/cmsis-dap/SW_DP.c
    dhserver.c
    dnserver.c
    ${PICO_TINYUSB_PATH}/lib/networking/rndis_reports.c
)

set(PICOLAB_SYS_CLOCK_KHZ "" CACHE STRING "System clock in kHz (empty uses the board_config.h default)")
if (PICOLAB_SYS_CLOCK_KHZ)
    target_compile_definitions(pico_lab PRIVATE PICOLAB_SYS_CLOCK_KHZ=${PICOLAB_SYS_CLOCK_KHZ})
endif()

set(PICOLAB_VERSION "1.0.0")
target_compile_definitions(pico_lab PRIVATE
    PICOLAB_FIRMWARE_VERSION="${PICOLAB_VERSION}"
    PICO_MALLOC_PANIC=0 # The agent API answers with an error when memory runs out
    PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE=1
    PICO_USB_RESET_SUPPORT_MS_OS_20_DESCRIPTOR=0
    PICO_USB_RESET_INCLUDE_DEFAULT_APP_DRIVER_CB=0
)

pico_generate_pio_header(pico_lab ${CMAKE_CURRENT_LIST_DIR}/logic_analyzer.pio)

# Disable standard standard USB I/O to prevent conflicts
pico_enable_stdio_usb(pico_lab 0)
pico_enable_stdio_uart(pico_lab 0)

# Tell CMake where to find tusb_config.h and lwipopts.h
target_include_directories(pico_lab PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/third_party/cmsis-dap
    ${PICO_TINYUSB_PATH}/lib/networking
)

# Create a dummy library for HTML content
pico_add_library(pico_httpd_content NOFLAG)

# Convert raw web files into C code automatically
pico_set_lwip_httpd_content(pico_httpd_content INTERFACE 
    ${CMAKE_CURRENT_LIST_DIR}/html/index.html
    ${CMAKE_CURRENT_LIST_DIR}/html/style.css
    ${CMAKE_CURRENT_LIST_DIR}/html/app.js
    ${CMAKE_CURRENT_LIST_DIR}/html/uart-ansi.js
    ${CMAKE_CURRENT_LIST_DIR}/html/port-locks.js
    ${CMAKE_CURRENT_LIST_DIR}/html/command-slots.js
    ${CMAKE_CURRENT_LIST_DIR}/html/dashboard.js
    ${CMAKE_CURRENT_LIST_DIR}/html/codemirror.min.js
    ${CMAKE_CURRENT_LIST_DIR}/html/codemirror.min.css
    ${CMAKE_CURRENT_LIST_DIR}/html/codemirror-javascript.min.js
    ${CMAKE_CURRENT_LIST_DIR}/html/codemirror-license.txt
    ${CMAKE_CURRENT_LIST_DIR}/html/automation-editor.js
    ${CMAKE_CURRENT_LIST_DIR}/html/dseg7-classic.woff2
    ${CMAKE_CURRENT_LIST_DIR}/html/dseg14-classic.woff2
    ${CMAKE_CURRENT_LIST_DIR}/html/roboto-mono-latin.woff2
    ${CMAKE_CURRENT_LIST_DIR}/html/dseg-license.txt
    ${CMAKE_CURRENT_LIST_DIR}/html/roboto-mono-license.txt
    ${CMAKE_CURRENT_LIST_DIR}/html/automation.js
    ${CMAKE_CURRENT_LIST_DIR}/html/automation-api.txt
    ${CMAKE_CURRENT_LIST_DIR}/html/agent-tools.json
    ${CMAKE_CURRENT_LIST_DIR}/html/ok.json
    ${CMAKE_CURRENT_LIST_DIR}/html/power-error.json
    ${CMAKE_CURRENT_LIST_DIR}/html/invalid-command.json
    ${CMAKE_CURRENT_LIST_DIR}/html/uart-busy.json
    ${CMAKE_CURRENT_LIST_DIR}/html/uart-too-large.json
    ${CMAKE_CURRENT_LIST_DIR}/html/uart-error.json
    ${CMAKE_CURRENT_LIST_DIR}/html/bus-busy.json
    ${CMAKE_CURRENT_LIST_DIR}/html/debug_probe_busy.json
    ${CMAKE_CURRENT_LIST_DIR}/html/forbidden.json
    ${CMAKE_CURRENT_LIST_DIR}/html/lease-busy.json
    ${CMAKE_CURRENT_LIST_DIR}/html/lease-lost.json
    ${CMAKE_CURRENT_LIST_DIR}/html/winbox.js
    ${CMAKE_CURRENT_LIST_DIR}/html/winbox.min.css
    ${CMAKE_CURRENT_LIST_DIR}/html/wallpaper.svg
    ${CMAKE_CURRENT_LIST_DIR}/html/pinout_pico2.webp
    ${CMAKE_CURRENT_LIST_DIR}/html/pinout_picolab.webp
)

# lwIP's web server does not show request headers to GET handlers. Build a copy that asks
# picolab_http_get_allowed() in main.c first, so other websites cannot send commands.
set(HTTPD_SOURCE ${PICO_LWIP_PATH}/src/apps/http/httpd.c)
set(HTTPD_PATCHED ${CMAKE_CURRENT_BINARY_DIR}/httpd_checked.c)
set(HTTPD_CALL "return http_find_file(hs, uri, is_09);")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${HTTPD_SOURCE})
file(READ ${HTTPD_SOURCE} HTTPD_TEXT)
string(FIND "${HTTPD_TEXT}" "${HTTPD_CALL}" HTTPD_FIRST)
string(FIND "${HTTPD_TEXT}" "${HTTPD_CALL}" HTTPD_LAST REVERSE)
if (HTTPD_FIRST EQUAL -1 OR NOT HTTPD_FIRST EQUAL HTTPD_LAST)
    message(FATAL_ERROR "lwIP httpd.c has changed; update the request check in CMakeLists.txt")
endif()
string(REPLACE "${HTTPD_CALL}"
    "extern int picolab_http_get_allowed(const char *uri, const char *headers, u16_t headers_length);
            if (!picolab_http_get_allowed(uri, sp2 + 1, (u16_t)(data + data_len - (sp2 + 1)))) uri = \"/forbidden.json\";
            ${HTTPD_CALL}"
    HTTPD_TEXT "${HTTPD_TEXT}")
# lwIP only queues the start of a POST reply that is sent outside its callbacks. Replies too long
# for one write, such as the MCP tool list, would wait 2 s for the next poll.
set(HTTPD_POST_REPLY "http_handle_post_finished(hs);
          http_send(hs->pcb, hs);")
string(FIND "${HTTPD_TEXT}" "${HTTPD_POST_REPLY}" HTTPD_FIRST)
string(FIND "${HTTPD_TEXT}" "${HTTPD_POST_REPLY}" HTTPD_LAST REVERSE)
if (HTTPD_FIRST EQUAL -1 OR NOT HTTPD_FIRST EQUAL HTTPD_LAST)
    message(FATAL_ERROR "lwIP httpd.c has changed; update the POST reply fix in CMakeLists.txt")
endif()
string(REPLACE "${HTTPD_POST_REPLY}"
    "http_handle_post_finished(hs);
          if (http_send(hs->pcb, hs)) altcp_output(hs->pcb);"
    HTTPD_TEXT "${HTTPD_TEXT}")
file(CONFIGURE OUTPUT ${HTTPD_PATCHED} CONTENT "${HTTPD_TEXT}" @ONLY)
get_target_property(HTTP_SOURCES pico_lwip_http INTERFACE_SOURCES)
list(TRANSFORM HTTP_SOURCES REPLACE "^.*/httpd\\.c$" "${HTTPD_PATCHED}")
if (NOT HTTPD_PATCHED IN_LIST HTTP_SOURCES)
    message(FATAL_ERROR "The Pico SDK no longer builds httpd.c in pico_lwip_http")
endif()
set_target_properties(pico_lwip_http PROPERTIES INTERFACE_SOURCES "${HTTP_SOURCES}")
target_include_directories(pico_lab PRIVATE ${PICO_LWIP_PATH}/src/apps/http)

# Link the necessary Pico SDK, TinyUSB, and lwIP libraries
target_link_libraries(pico_lab PRIVATE
    pico_stdlib
    tinyusb_device
    tinyusb_board
    pico_lwip
    pico_lwip_http
    pico_httpd_content
    hardware_pwm
    hardware_vreg
    hardware_adc
    hardware_dma
    hardware_uart
    hardware_pio
    pico_multicore
    pico_flash
    pico_sync
    hardware_i2c
    hardware_spi
    pico_status_led
    pico_usb_reset
)

# Add extra build steps to generate UF2, BIN, etc.
pico_add_extra_outputs(pico_lab)