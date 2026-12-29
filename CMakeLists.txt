# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
cmake_minimum_required(VERSION 3.22)
set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards )
#set(PICO_PLATFORM "rp2040" CACHE STRING "Chip type")
set(PICO_PLATFORM "rp2350" CACHE STRING "Chip type")
#set(PICO_BOARD "murmulator" CACHE STRING "Board type")
set(PICO_BOARD "murmulator2" CACHE STRING "Board type")
#set(PICO_BOARD "olimex-pico-pc" CACHE STRING "Board type")
#set(PICO_BOARD "waveshare_rp2350_pizero" CACHE STRING "Board type")

if(${PICO_BOARD} MATCHES "waveshare_rp2350_pizero")
    # Waveshare RP2350-PiZero (z0p2): RP2350B, 16 MB flash, HDMI on GPIO32..39,
    # sound through an I2S module (PCM5102A) on GP10..12, USB keyboard.
    set(PICO_FLASH_SIZE_BYTES 16777216 CACHE STRING "" FORCE)
    set(HDMI ON CACHE BOOL "Enable HDMI display" FORCE)
endif()
include(pico_sdk_import.cmake)

project(lynx C CXX ASM)
# one place for the version: menu footer (PICO_PROGRAM_VERSION_STRING),
# binary info and the output file name
set(PICO_LYNX_VERSION "2.2.11")

option(I2S "Enable I2S sound" OFF) # TDA1387
# obsolete, not built any more: the I2S builds are for the TDA1387
option(I2S_CS4334 "Enable I2S CS4334 sound" OFF)
option(VGA "Enable VGA" OFF)
option(TFT "Enable TFT display" OFF)
option(ILI9341 "Enable TFT ILI9341 display" OFF)
option(HDMI "Enable HDMI display" OFF)
option(TV "Enable TV composite output" OFF)
option(SOFTTV "Enable TV soft composite output" OFF)
if( ${PICO_PLATFORM} MATCHES "rp2350" )
# obsolete, not used any more (.m1p2 / .m2p2 files): only the .uf2 is built
option(m1p2launcher "Enable m1p2-launcher support" OFF)
endif()

#set(m1p2launcher ON) # obsolete, see above
if (NOT ${PICO_BOARD} MATCHES "olimex-pico-pc") # the PICO-PC audio jack is PWM
set(I2S ON)
endif()
#set(TFT ON)
#set(ILI9341 ON)
set(HDMI ON)
#set(TV ON)
#set(SOFTTV ON)
set(I2S ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
#add_compile_options(-flto)
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS} -funroll-loops -ffast-math -feliminate-unused-debug-types -ffunction-sections -fdata-sections -Ofast")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -funroll-loops -fno-rtti -ffast-math -feliminate-unused-debug-types -ffunction-sections -fdata-sections -Ofast")

set(OUTPUT_DIR "${CMAKE_SOURCE_DIR}/bin/${PICO_PLATFORM}/${CMAKE_BUILD_TYPE}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
pico_sdk_init()

add_subdirectory(drivers/audio)

add_subdirectory(drivers/vga-nextgen)
add_subdirectory(drivers/st7789)
add_subdirectory(drivers/hdmi)
add_subdirectory(drivers/tv)
add_subdirectory(drivers/tv-software)

add_subdirectory(drivers/graphics)

# INCLUDE FILES THAT SHOULD BE COMPILED:
file(GLOB_RECURSE SRC "src/*.cpp" "src/*.c")

message(STATUS "Add source files:")
foreach (SRC_FILE IN LISTS SRC)
	message(STATUS "${SRC_FILE}")
endforeach ()
message(STATUS "")

add_executable(${PROJECT_NAME} ${SRC})

if( ${PICO_PLATFORM} MATCHES "rp2040" )
	pico_define_boot_stage2(slower_boot2 ${PICO_DEFAULT_BOOT_STAGE2_FILE})
	target_compile_definitions(slower_boot2 PRIVATE PICO_FLASH_SPI_CLKDIV=4)
	pico_set_boot_stage2(${PROJECT_NAME} slower_boot2)
	if ( ${PICO_BOARD} MATCHES "murmulator2")
		SET(BUILD_NAME "m2p1-${PROJECT_NAME}")
	elseif ( ${PICO_BOARD} MATCHES "olimex-pico-pc")
		SET(BUILD_NAME "PCp1-${PROJECT_NAME}")
	else()
		SET(BUILD_NAME "m1p1-${PROJECT_NAME}")
	endif()
else()
    if (m1p2launcher)
		pico_set_linker_script(${PROJECT_NAME} "${CMAKE_SOURCE_DIR}/memmap.ld")
	endif()
	# The flash setup of pico-386, as pico-gameboy: the bootrom finds a
	# working read mode (no embedded boot2), main() sets QE and quad XIP,
	# clocks.c keeps the boot flash timing at any clk_sys.
	add_subdirectory(drivers/flash-config)
	target_link_libraries(${PROJECT_NAME} PRIVATE flash-config)
	target_compile_definitions(${PROJECT_NAME} PRIVATE PICO_EMBED_XIP_SETUP=0)
	if ( ${PICO_BOARD} MATCHES "murmulator2")
		SET(BUILD_NAME "m2p2-${PROJECT_NAME}")
	elseif ( ${PICO_BOARD} MATCHES "olimex-pico-pc")
		SET(BUILD_NAME "PCp2-${PROJECT_NAME}")
	elseif ( ${PICO_BOARD} MATCHES "waveshare_rp2350_pizero")
		SET(BUILD_NAME "z0p2-${PROJECT_NAME}")
	else()
		SET(BUILD_NAME "m1p2-${PROJECT_NAME}")
	endif()
endif()

if ( ${PICO_BOARD} MATCHES "murmulator2")
pico_set_program_name(lynx "Atari Lynx emulator by xrip for MURMULATOR 2.0 board")
elseif ( ${PICO_BOARD} MATCHES "olimex-pico-pc")
pico_set_program_name(lynx "Atari Lynx emulator by xrip for Olimex RP2040-PICO-PC")
elseif ( ${PICO_BOARD} MATCHES "waveshare_rp2350_pizero")
pico_set_program_name(lynx "Atari Lynx emulator by xrip for Waveshare RP2350-PiZero")
else()
pico_set_program_name(lynx "Atari Lynx emulator by xrip for MURMULATOR 1.x board")
endif()
pico_set_program_version(lynx "${PICO_LYNX_VERSION}")

target_include_directories(${PROJECT_NAME} PRIVATE src)

# Common (the pico-launcher submodule) owns the shared FATFS, SD, keyboard,
# gamepad (NES, I2C, USB) and USB drivers and the file browser.  The emulator
# keeps its own renderer, audio, clocks and cartridge loader.
if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/launcher/src/resident_keyboard.h")
	message(FATAL_ERROR "Initialize/update the pico-launcher submodule (git submodule update --init launcher)")
endif()
# LAUNCHER_FOLLOW_MAIN (ON): configure checks out the current pico-launcher
# main in launcher/; OFF: the commit recorded here (releases, edits in launcher/).
include("${CMAKE_CURRENT_SOURCE_DIR}/launcher/cmake/LauncherFollowMain.cmake" OPTIONAL
        RESULT_VARIABLE launcher_follow_main)
if (launcher_follow_main) # an older launcher revision has no such module
	ch_launcher_follow_main("${CMAKE_CURRENT_SOURCE_DIR}/launcher")
endif()
add_subdirectory(launcher EXCLUDE_FROM_ALL)
string(REGEX MATCH "^[^-]+" launcher_profile "${BUILD_NAME}")
ch_launcher_add_common(lynx_common PROFILE "${launcher_profile}" HID ON)
target_link_libraries(${PROJECT_NAME} PRIVATE lynx_common)

IF(TFT)
	target_link_libraries(${PROJECT_NAME} PRIVATE st7789)
	target_compile_definitions(${PROJECT_NAME} PRIVATE TFT)
	SET(BUILD_NAME "${BUILD_NAME}-TFT")
	IF(ILI9341)
		SET(BUILD_NAME "${BUILD_NAME}-ILI9341")
		set(launcher_video TFT-ILI9341)
		target_compile_definitions(${PROJECT_NAME} PRIVATE ILI9341)
	ELSE()
		SET(BUILD_NAME "${BUILD_NAME}-ST7789")
		set(launcher_video TFT-ST7789)
	ENDIF()
ELSEIF(HDMI)
	target_link_libraries(${PROJECT_NAME} PRIVATE hdmi)
	target_compile_definitions(${PROJECT_NAME} PRIVATE HDMI)
	SET(BUILD_NAME "${BUILD_NAME}-HDMI")
	set(launcher_video HDMI)
ELSEIF(TV)
	target_compile_definitions(${PROJECT_NAME} PRIVATE TV)
	target_link_libraries(${PROJECT_NAME} PRIVATE tv)
	SET(BUILD_NAME "${BUILD_NAME}-TV")
	set(launcher_video TV)
ELSEIF(SOFTTV)
	target_compile_definitions(${PROJECT_NAME} PRIVATE SOFTTV)
	target_link_libraries(${PROJECT_NAME} PRIVATE tv-software)
	SET(BUILD_NAME "${BUILD_NAME}-TV-SOFT")
	set(launcher_video TV-SOFT)
ELSE()
	target_compile_definitions(${PROJECT_NAME} PRIVATE VGA)
	target_link_libraries(${PROJECT_NAME} PRIVATE vga-nextgen)
	SET(BUILD_NAME "${BUILD_NAME}-VGA")
	set(launcher_video VGA)
ENDIF()

IF(NOT I2S)
	target_compile_definitions(${PROJECT_NAME} PRIVATE AUDIO_PWM)
	SET(BUILD_NAME "${BUILD_NAME}-PWM")
ELSEIF(I2S_CS4334)
	target_compile_definitions(${PROJECT_NAME} PRIVATE I2S_CS4334)
	SET(BUILD_NAME "${BUILD_NAME}-I2S-CS4334")
ELSE()
	SET(BUILD_NAME "${BUILD_NAME}-I2S")
ENDIF()

SET(BUILD_NAME "${BUILD_NAME}-${PICO_LYNX_VERSION}")

set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "${BUILD_NAME}")

target_link_libraries(${PROJECT_NAME} PRIVATE
		graphics
		audio

		pico_runtime
        pico_stdlib
        pico_multicore
        hardware_dma
        hardware_pio
        hardware_i2c
        hardware_interp
        hardware_timer
        hardware_clocks
        hardware_pwm
        hardware_flash
        hardware_xip_cache

		tinyusb_board
)

target_link_options(${PROJECT_NAME} PRIVATE -Xlinker --print-memory-usage --data-sections --function-sections)
# The built-in LED shows the SD card and flash erase/program work
# (src/activity_led.c); XIP reads do not touch it.
target_link_options(${PROJECT_NAME} PRIVATE
	-Wl,--wrap=disk_initialize -Wl,--wrap=disk_read -Wl,--wrap=disk_write -Wl,--wrap=disk_ioctl
	-Wl,--wrap=flash_range_erase -Wl,--wrap=flash_range_program)
# The launcher's application ABI; the normal P1/P2 UF2 contains a board/video-
# matched, independently linked Resident (2 MiB is the minimum flash capacity
# for the packed image).
if (m1p2launcher AND NOT PICO_PLATFORM STREQUAL "rp2040")
	ch_launcher_add_application_abi(${PROJECT_NAME} LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/memmap.ld")
elseif (PICO_PLATFORM MATCHES "^(rp2040|rp2350(-arm-s)?)$")
	ch_launcher_add_application_abi(${PROJECT_NAME} EMBED_RESIDENT)
	ch_launcher_add_resident(lynx_resident INSTALLABLE
		PROFILE "${launcher_profile}" VIDEO "${launcher_video}" HID ON FLASH_KIB 2048)
	ch_launcher_embed_resident(${PROJECT_NAME} lynx_resident)
else()
	ch_launcher_add_application_abi(${PROJECT_NAME})
endif()

pico_enable_stdio_uart(${PROJECT_NAME} 0)
pico_enable_stdio_usb(${PROJECT_NAME} 0)
pico_add_extra_outputs(${PROJECT_NAME})
