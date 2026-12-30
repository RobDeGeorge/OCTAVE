# QtTest suite for the C++ backend. Each test compiles the sources it needs
# (no shared library of the managers yet), runs headless on the offscreen
# platform, and is registered with ctest:
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug   # OCTAVE_BUILD_TESTS defaults ON
#   cmake --build build -j
#   ctest --test-dir build --output-on-failure

find_package(Qt6 REQUIRED COMPONENTS Test)

set(OCTAVE_SRC "${CMAKE_SOURCE_DIR}/src")

# octave_add_test(<name> [SOURCES <src/... relative>...] [LIBS <targets>...])
# builds <name>.cpp plus SOURCES into a test executable and registers it.
function(octave_add_test name)
    cmake_parse_arguments(T "" "" "SOURCES;LIBS;DEFINES" ${ARGN})
    set(srcs "${name}.cpp")
    foreach(s IN LISTS T_SOURCES)
        list(APPEND srcs "${OCTAVE_SRC}/${s}")
    endforeach()
    add_executable(${name} ${srcs})
    octave_own_code(${name})
    target_include_directories(${name} PRIVATE "${OCTAVE_SRC}" "${CMAKE_BINARY_DIR}/generated")
    # Network: settingsmanager.cpp, which most tests compile, looks a host up (theme art)
    target_link_libraries(${name} PRIVATE Qt6::Test Qt6::Core Qt6::Network ${T_LIBS})
    target_compile_definitions(${name} PRIVATE
        OCTAVE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        OCTAVE_VERSION="${PROJECT_VERSION}"
        ${T_DEFINES})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_CONTROLS_STYLE=Basic"
        TIMEOUT 120)
endfunction()

# OBDManager is one class in several files, and its worker
set(OCTAVE_OBD_MANAGER_SOURCES
    managers/obdmanager.h managers/obdmanager.cpp
    managers/obdmanager_connection.cpp managers/obdmanager_polling.cpp
    managers/obdmanager_diagnostics.cpp managers/obdmanager_android.cpp
    managers/obdconnectionworker.h managers/obdconnectionworker.cpp
    managers/derivedparameters.h managers/derivedparameters.cpp)

octave_add_test(tst_elm327protocol SOURCES managers/elm327protocol.cpp managers/parametercatalog.h managers/parametercatalog.cpp)
octave_add_test(tst_dtcdescriptions SOURCES managers/dtcdescriptions.h managers/dtcdescriptions.cpp)
# The license texts of Settings > About: same resource as the app's
octave_add_test(tst_licensetexts SOURCES util/licensetexts.h util/licensetexts.cpp)
octave_add_license_texts(tst_licensetexts)
octave_add_test(tst_adaptivebitrate)
octave_add_test(tst_audiocushion)
octave_add_test(tst_settingsmanager SOURCES managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui)
if(UNIX)   # the crash path it tests is the POSIX one (signals); each case re-runs the binary as a child
    octave_add_test(tst_logger SOURCES util/logger.h util/logger.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui)
endif()
octave_add_test(tst_volumecontroller SOURCES managers/volumecontroller.h managers/volumecontroller.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui)
octave_add_test(tst_shiftlightmanager SOURCES managers/shiftlightmanager.h managers/shiftlightmanager.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui)
octave_add_test(tst_parametercatalog
    SOURCES managers/parametercatalog.h managers/parametercatalog.cpp managers/elm327protocol.cpp
    LIBS Qt6::Gui Qt6::Qml)
octave_add_test(tst_derivedparameters
    SOURCES managers/derivedparameters.h managers/derivedparameters.cpp managers/parametercatalog.h managers/parametercatalog.cpp)
octave_add_test(tst_custompids
    SOURCES managers/custompids.h managers/custompids.cpp managers/parametercatalog.h managers/parametercatalog.cpp
            managers/elm327protocol.cpp managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::Qml)
octave_add_test(tst_parameterstore
    SOURCES managers/parameterstore.h managers/parameterstore.cpp managers/parametercatalog.h managers/parametercatalog.cpp
    LIBS Qt6::Gui Qt6::Qml)
octave_add_test(tst_dashboardmanager SOURCES managers/dashboardmanager.h managers/dashboardmanager.cpp
                util/dashboardgrid.h util/dashboardgrid.cpp managers/parametercatalog.h managers/parametercatalog.cpp
                LIBS Qt6::Gui)
octave_add_test(tst_dashboardwidgets
    SOURCES managers/dashboardmanager.h managers/dashboardmanager.cpp util/dashboardgrid.h util/dashboardgrid.cpp
            managers/parametercatalog.h managers/parametercatalog.cpp managers/parameterstore.h managers/parameterstore.cpp
            managers/themecatalog.h managers/themecatalog.cpp
    LIBS Qt6::Gui Qt6::Qml Qt6::Quick)
octave_add_test(tst_triprecorder
    SOURCES managers/tripstore.h managers/tripstore.cpp managers/triprecorder.h managers/triprecorder.cpp
            ${OCTAVE_OBD_MANAGER_SOURCES} managers/dtcdescriptions.h managers/dtcdescriptions.cpp managers/parametercatalog.h managers/parametercatalog.cpp
            managers/elm327protocol.cpp managers/rfcommsocket.h managers/rfcommsocket.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::SerialPort octave_sqlite)
octave_add_test(tst_esp32readbuffer SOURCES managers/esp32volumemanager.h managers/esp32volumemanager.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui Qt6::SerialPort)
# Port selection and the no-writes-before-the-knob-speaks rule, over a pty (Linux)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    octave_add_test(tst_esp32volumemanager SOURCES managers/esp32volumemanager.h managers/esp32volumemanager.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui Qt6::SerialPort)
endif()
# The IMU / gesture managers follow their settings (desktop Linux builds use I2C)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    octave_add_test(tst_sensorsettings
        SOURCES managers/berryimumanager.h managers/berryimumanager.cpp
                managers/gesturemanager.h managers/gesturemanager.cpp
                managers/settingsmanager.h managers/settingsmanager.cpp
        LIBS Qt6::Gui)
endif()
octave_add_test(tst_obdmanager
    SOURCES ${OCTAVE_OBD_MANAGER_SOURCES} managers/dtcdescriptions.h managers/dtcdescriptions.cpp managers/parametercatalog.h managers/parametercatalog.cpp
            managers/elm327protocol.cpp managers/rfcommsocket.h managers/rfcommsocket.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::SerialPort)

# Integration: the real OBD stack against the simulated adapter (src/sim/)
octave_add_test(tst_obdsim
    SOURCES ${OCTAVE_OBD_MANAGER_SOURCES} managers/dtcdescriptions.h managers/dtcdescriptions.cpp managers/parametercatalog.h managers/parametercatalog.cpp
            managers/elm327protocol.cpp managers/rfcommsocket.h managers/rfcommsocket.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
            managers/busmonitor.h managers/busmonitor.cpp
            sim/carsim.h sim/carsim.cpp sim/simelm327.h sim/simelm327.cpp
    LIBS Qt6::Gui Qt6::SerialPort)

# The adapter finder's hand-off connects to the simulated adapter (src/sim/)
set(_finder_sources managers/obdadapterfinder.h managers/obdadapterfinder.cpp)
set(_finder_libs Qt6::Gui Qt6::SerialPort Qt6::Bluetooth)
set(_finder_defines)
if(TARGET Qt6::DBus)   # Linux: the BlueZ pairing agent, as in the app
    list(APPEND _finder_sources platform/bluezpairer.h platform/bluezpairer.cpp)
    list(APPEND _finder_libs Qt6::DBus)
    list(APPEND _finder_defines OCTAVE_BLUEZ)
endif()
# The BLE HID mouse (AirPlay iPhone control) over BlueZ; the live part runs
# only with OCTAVE_TEST_BT_LIVE=1
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TARGET Qt6::DBus)
    octave_add_test(tst_bluezhidmouse SOURCES platform/bluezhidmouse.h platform/bluezhidmouse.cpp
        LIBS Qt6::DBus DEFINES OCTAVE_BLUEZ)
endif()
octave_add_test(tst_obdadapterfinder
    SOURCES ${_finder_sources}
            ${OCTAVE_OBD_MANAGER_SOURCES} managers/dtcdescriptions.h managers/dtcdescriptions.cpp managers/parametercatalog.h managers/parametercatalog.cpp
            managers/elm327protocol.cpp managers/rfcommsocket.h managers/rfcommsocket.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
            sim/carsim.h sim/carsim.cpp sim/simelm327.h sim/simelm327.cpp
    LIBS ${_finder_libs}
    DEFINES ${_finder_defines})

# MediaManager reads tags with TagLib, as the app does
if(TARGET TagLib::tag)
    set(_taglib TagLib::tag)
else()
    set(_taglib PkgConfig::TAGLIB)
endif()
octave_add_test(tst_mediamanager
    SOURCES managers/mediamanager.h managers/mediamanager.cpp util/folderbrowser.h util/folderbrowser.cpp service/staticfiles.h service/staticfiles.cpp util/units.h util/units.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::Multimedia Qt6::Concurrent ${_taglib})

octave_add_test(tst_musicdeviceassets)
octave_add_test(tst_vehiclegate SOURCES managers/themecatalog.h managers/themecatalog.cpp managers/dashboardmanager.h managers/dashboardmanager.cpp util/dashboardgrid.h util/dashboardgrid.cpp managers/parametercatalog.h managers/parametercatalog.cpp managers/parameterstore.h managers/parameterstore.cpp LIBS Qt6::Gui Qt6::Qml Qt6::Quick)

octave_add_test(tst_phonemirrorview SOURCES managers/themecatalog.h managers/themecatalog.cpp LIBS Qt6::Gui Qt6::Qml Qt6::Quick Qt6::Multimedia)
# TripHistory.qml's Trends view against a fake tripRecorder
octave_add_test(tst_triphistoryview SOURCES managers/themecatalog.h managers/themecatalog.cpp managers/parametercatalog.h managers/parametercatalog.cpp
    LIBS Qt6::Gui Qt6::Qml Qt6::Quick)
# The bottom / side bar's geometry (frontend/BottomBarLayout.js) over a grid of sizes
octave_add_test(tst_bottombarlayout LIBS Qt6::Qml)
octave_add_test(tst_errortoast SOURCES managers/themecatalog.h managers/themecatalog.cpp LIBS Qt6::Gui Qt6::Qml Qt6::Quick)
# The theme table as data and the palette in force
octave_add_test(tst_themecatalog SOURCES managers/themecatalog.h managers/themecatalog.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui)

# QML fixtures (tests/fixtures/), each run in its own qmlfixturehost process
add_executable(qmlfixturehost qmlfixturehost.cpp
    "${OCTAVE_SRC}/managers/settingsmanager.h" "${OCTAVE_SRC}/managers/settingsmanager.cpp"
    "${OCTAVE_SRC}/managers/shiftlightmanager.h" "${OCTAVE_SRC}/managers/shiftlightmanager.cpp"
    "${OCTAVE_SRC}/util/assetstore.h" "${OCTAVE_SRC}/util/assetstore.cpp"
    "${OCTAVE_SRC}/util/units.h" "${OCTAVE_SRC}/util/units.cpp"
    "${OCTAVE_SRC}/managers/themecatalog.h" "${OCTAVE_SRC}/managers/themecatalog.cpp")
target_include_directories(qmlfixturehost PRIVATE "${OCTAVE_SRC}" "${CMAKE_BINARY_DIR}/generated")
target_compile_definitions(qmlfixturehost PRIVATE OCTAVE_SOURCE_DIR="${CMAKE_SOURCE_DIR}" OCTAVE_VERSION="${PROJECT_VERSION}")
target_link_libraries(qmlfixturehost PRIVATE Qt6::Gui Qt6::Qml Qt6::Quick Qt6::Test)
set(_fixture_defines OCTAVE_QML_FIXTURE_HOST="$<TARGET_FILE:qmlfixturehost>")
octave_add_test(tst_qmlfixtures DEFINES ${_fixture_defines})
add_dependencies(tst_qmlfixtures qmlfixturehost)
set_tests_properties(tst_qmlfixtures PROPERTIES TIMEOUT 300)
# 106 s of the default 120 on a hosted runner (11 s on a desktop)
set_tests_properties(tst_dashboardwidgets PROPERTIES TIMEOUT 300)

# Phone mirror: the client (and the manager on top) with tests/cpp/fake-adb.sh
# as adb; the decoding tests need libavcodec, as the app does
set(_mirror_libs Qt6::Gui Qt6::Multimedia Qt6::Network)
set(_mirror_defines)
if(OCTAVE_HAVE_FFMPEG)
    if(WIN32)
        list(APPEND _mirror_libs ${FFMPEG_LIBRARIES})
    else()
        list(APPEND _mirror_libs PkgConfig::FFMPEG)
    endif()
    list(APPEND _mirror_defines OCTAVE_HAVE_FFMPEG)
endif()
octave_add_test(tst_scrcpyclient
    SOURCES phone_mirror/scrcpyclient.h phone_mirror/scrcpyclient.cpp phone_mirror/adaptivebitrate.h phone_mirror/audiocushion.h util/h264decoder.h util/h264decoder.cpp
    LIBS ${_mirror_libs}
    DEFINES ${_mirror_defines})
if(WIN32 AND OCTAVE_HAVE_FFMPEG)
    target_include_directories(tst_scrcpyclient PRIVATE ${FFMPEG_INCLUDE_DIRS})
endif()
octave_add_test(tst_phonemirror
    SOURCES managers/phonemirrormanager.h managers/phonemirrormanager.cpp service/staticfiles.h service/staticfiles.cpp
            phone_mirror/scrcpyclient.h phone_mirror/scrcpyclient.cpp phone_mirror/adaptivebitrate.h phone_mirror/audiocushion.h util/h264decoder.h util/h264decoder.cpp
            phone_mirror/qrcodegen.hpp phone_mirror/qrcodegen.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS ${_mirror_libs}
    DEFINES ${_mirror_defines})
if(WIN32 AND OCTAVE_HAVE_FFMPEG)
    target_include_directories(tst_phonemirror PRIVATE ${FFMPEG_INCLUDE_DIRS})
endif()
# Spotify Web API: PKCE, the sign-in URL, reading library / player JSON
octave_add_test(tst_spotifyapi SOURCES managers/spotifyapi.h managers/spotifyapi.cpp)
# NowPlaying over the real MediaManager and PhoneMirrorManager
octave_add_test(tst_nowplaying
    SOURCES managers/nowplaying.h managers/nowplaying.cpp managers/androidautomedia.h managers/androidautomedia.cpp
            managers/spotifymanager.h managers/spotifymanager.cpp managers/spotifyapi.h managers/spotifyapi.cpp
            managers/mediamanager.h managers/mediamanager.cpp util/folderbrowser.h util/folderbrowser.cpp service/staticfiles.h service/staticfiles.cpp util/units.h util/units.cpp
            managers/phonemirrormanager.h managers/phonemirrormanager.cpp
            phone_mirror/scrcpyclient.h phone_mirror/scrcpyclient.cpp phone_mirror/adaptivebitrate.h phone_mirror/audiocushion.h util/h264decoder.h util/h264decoder.cpp
            phone_mirror/qrcodegen.hpp phone_mirror/qrcodegen.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS ${_mirror_libs} Qt6::Concurrent ${_taglib}
    DEFINES ${_mirror_defines})
if(WIN32 AND OCTAVE_HAVE_FFMPEG)
    target_include_directories(tst_nowplaying PRIVATE ${FFMPEG_INCLUDE_DIRS})
endif()
# The native Android Auto receiver's protocol core against a fake phone
if(OCTAVE_HAVE_NATIVE_AA)
    octave_add_test(tst_androidauto
        SOURCES android_auto/aapproto.h android_auto/aapproto.cpp android_auto/aapframer.h android_auto/aapframer.cpp
                android_auto/aaptls.h android_auto/aaptls.cpp android_auto/aapsession.h android_auto/aapsession.cpp
        LIBS OpenSSL::SSL OpenSSL::Crypto
        DEFINES OCTAVE_HAVE_NATIVE_AA)
endif()
# The AirPlay receiver (metadata, volume, an RTSP /info on loopback) and the
# manager's pointer path and touch calibration, without an iPhone
if(OCTAVE_HAVE_AIRPLAY)
    octave_add_test(tst_airplay
        SOURCES airplay/airplayreceiver.h airplay/airplayreceiver.cpp airplay/pointerpath.h airplay/pointerpath.cpp
                util/h264decoder.h util/h264decoder.cpp
                managers/airplaymanager.h managers/airplaymanager.cpp
                managers/settingsmanager.h managers/settingsmanager.cpp
                managers/volumecontroller.h managers/volumecontroller.cpp
        LIBS octave_uxplay ${_mirror_libs}
        DEFINES OCTAVE_HAVE_AIRPLAY ${_mirror_defines})
endif()
# The bundled phone server, as in the app (ScrcpyClient::available() checks it)
qt_add_resources(tst_phonemirror "phone_server"
    PREFIX "/phone-server"
    BASE "${CMAKE_SOURCE_DIR}/tools/phone-server"
    FILES "${CMAKE_SOURCE_DIR}/tools/phone-server/octave-phone-server")

# The whole app boots (--smoke), and with the dev tooling --dev --profile too
set(_boot_defines OCTAVE_APP_BINARY="$<TARGET_FILE:octave>")
if(OCTAVE_DEV_TOOLS)
    list(APPEND _boot_defines OCTAVE_DEV_TOOLS)
endif()
# Drives from one OCTAVE to another: the served files, a pull from a real
# octave --headless, the push over a fake adb
octave_add_test(tst_tripsync
    SOURCES managers/tripstore.h managers/tripstore.cpp managers/triprecorder.h managers/triprecorder.cpp
            managers/tripsync.h managers/tripsync.cpp service/staticfiles.h service/staticfiles.cpp
            ${OCTAVE_OBD_MANAGER_SOURCES} managers/dtcdescriptions.h managers/dtcdescriptions.cpp managers/parametercatalog.h managers/parametercatalog.cpp
            managers/elm327protocol.cpp managers/rfcommsocket.h managers/rfcommsocket.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::SerialPort Qt6::Network Qt6::Concurrent octave_sqlite
    DEFINES OCTAVE_APP_BINARY="$<TARGET_FILE:octave>")
add_dependencies(tst_tripsync octave)
set_tests_properties(tst_tripsync PROPERTIES TIMEOUT 300)
octave_add_test(tst_boot LIBS Qt6::Network DEFINES ${_boot_defines})
add_dependencies(tst_boot octave)
set_tests_properties(tst_boot PROPERTIES TIMEOUT 300)

octave_add_test(tst_audioanalyzer SOURCES managers/audioanalyzer.h managers/audioanalyzer.cpp
    LIBS Qt6::Gui Qt6::Multimedia Qt6::Concurrent)
octave_add_test(tst_qmlmodules SOURCES util/qmlmodules.h util/qmlmodules.cpp LIBS Qt6::Qml)
octave_add_test(tst_graphicsrenderer SOURCES util/graphicsrenderer.h util/graphicsrenderer.cpp LIBS Qt6::Gui Qt6::Qml Qt6::Quick)
octave_add_test(tst_uiwatchdog
    SOURCES util/uiwatchdog.h util/uiwatchdog.cpp util/logger.h util/logger.cpp managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui)
octave_add_test(tst_units SOURCES util/units.h util/units.cpp)
octave_add_test(tst_releasecheck SOURCES util/releasecheck.h util/releasecheck.cpp)
octave_add_test(tst_clock SOURCES managers/clock.h managers/clock.cpp managers/settingsmanager.h managers/settingsmanager.cpp LIBS Qt6::Gui)
octave_add_test(tst_fontcatalog SOURCES util/fontcatalog.h util/fontcatalog.cpp LIBS Qt6::Gui)
octave_add_test(tst_pathurl)
# Installable frontends: the manifest, folder / zip installs, the boot choice
octave_add_test(tst_frontendmanager
    SOURCES managers/frontendmanifest.h managers/frontendmanifest.cpp managers/frontendmanager.h managers/frontendmanager.cpp
    LIBS Qt6::CorePrivate)
# The vehicle shown: the built-in rig, a .glb copied in, hand-made folders, the active choice
octave_add_test(tst_vehiclemanager SOURCES managers/vehiclemanager.h managers/vehiclemanager.cpp)
# Folder browsing for remote UIs: confined to its roots
octave_add_test(tst_folderbrowser SOURCES util/folderbrowser.h util/folderbrowser.cpp)
octave_add_test(tst_servicebridge
    SOURCES service/commandserver.h service/commandserver.cpp service/protocol.h
            service/serviceregistry.h service/serviceregistry.cpp service/servicebridge.h service/servicebridge.cpp
            service/metadescribe.h service/metadescribe.cpp
            service/websocket.h service/websocket.cpp service/staticfiles.h service/staticfiles.cpp
            service/streamhub.h service/streamhub.cpp service/servicepairing.h service/servicepairing.cpp
            phone_mirror/qrcodegen.hpp phone_mirror/qrcodegen.cpp
            managers/settingsmanager.h managers/settingsmanager.cpp
            util/variantlistmodel.h util/variantlistmodel.cpp
    LIBS Qt6::Gui Qt6::Qml Qt6::Network)
octave_add_test(tst_serviceoptions SOURCES service/serviceoptions.h service/serviceoptions.cpp LIBS Qt6::Network)

# docs/api/ matches what the built app publishes (--dump-api)
octave_add_test(tst_apidocs DEFINES OCTAVE_APP_BINARY="$<TARGET_FILE:octave>")
add_dependencies(tst_apidocs octave)
# Everything the QML UI reaches is a published service member (step 7)
octave_add_test(tst_conformance)
octave_add_test(tst_websocket
    SOURCES service/commandserver.h service/commandserver.cpp service/websocket.h service/websocket.cpp
            service/staticfiles.h service/staticfiles.cpp
    LIBS Qt6::Gui Qt6::Qml Qt6::Network)
# --web-root: what a frontend directory serves, and what it refuses
octave_add_test(tst_staticfiles SOURCES service/staticfiles.h service/staticfiles.cpp)
# Protocol v2 pairing: codes, limits, hashed tokens, revoke, media tickets
octave_add_test(tst_servicepairing
    SOURCES service/servicepairing.h service/servicepairing.cpp
            phone_mirror/qrcodegen.hpp phone_mirror/qrcodegen.cpp managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::Network)
set_tests_properties(tst_servicepairing PROPERTIES TIMEOUT 120)
# The exec frontend supervisor with fake frontends (shell scripts)
octave_add_test(tst_frontendsupervisor
    SOURCES managers/frontendsupervisor.h managers/frontendsupervisor.cpp managers/frontendmanifest.h managers/frontendmanifest.cpp
            service/servicepairing.h service/servicepairing.cpp
            phone_mirror/qrcodegen.hpp phone_mirror/qrcodegen.cpp managers/settingsmanager.h managers/settingsmanager.cpp
    LIBS Qt6::Gui Qt6::Network)
# Media streams: the H.264 helpers and the hub's join / drop / config rules
octave_add_test(tst_streamhub
    SOURCES service/streamhub.h service/streamhub.cpp service/commandserver.h service/commandserver.cpp
            service/websocket.h service/websocket.cpp service/staticfiles.h service/staticfiles.cpp
    LIBS Qt6::Gui Qt6::Qml Qt6::Network)

# The Python SDK (sdk/python) against a real `octave --headless`
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME sdk_python
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s "${CMAKE_SOURCE_DIR}/sdk/python/tests")
    set_tests_properties(sdk_python PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen"
        TIMEOUT 180)
    # Many clients (tools/stream/service_load.py --check): 20 subscribers and a
    # call flood against `octave --headless --sim`; fails if a subscriber
    # loses events, the flood is not limited or the OBD poll rate moves 20 %
    add_test(NAME service_load_check
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/stream/service_load.py"
                $<TARGET_FILE:octave> 0 "${CMAKE_CURRENT_BINARY_DIR}/service_load_check" --check)
    # exit 77: an adb is installed here, and the check will not run beside one
    set_tests_properties(service_load_check PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    # AppCore's cross-manager wiring on the real binary (`octave --headless
    # --sim`): volume / mute to the outputs, RPM to the shift light, readings to
    # paramStore and the black box, gauge units to the catalog, a track change
    # to the saved state and the visualizer
    add_test(NAME wiring
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests/wiring" -p "check_*.py")
    set_tests_properties(wiring PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen"
        TIMEOUT 180)
    # tools/api/check_compat.py (CI's API compatibility gate) sorts changes right
    add_test(NAME api_compat
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s "${CMAKE_SOURCE_DIR}/tools/api/tests")
endif()

# The Go SDK (sdk/go): its generated files match docs/api, and the client
# runs against a real `octave --headless`. Only where Go is installed.
find_program(GO_EXECUTABLE go)
if(GO_EXECUTABLE)
    add_test(NAME sdk_go
        COMMAND ${GO_EXECUTABLE} test ./...
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/sdk/go")
    set_tests_properties(sdk_go PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen;GOFLAGS=-mod=mod;GOMAXPROCS=4"
        TIMEOUT 300)
endif()

# The starter templates (templates/): each runs against `octave --headless
# --sim` on a free port and must show readings and a playing track, so they
# cannot rot. Each only where its language is installed.
if(Python3_Interpreter_FOUND)
    add_test(NAME template_python
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s "${CMAKE_SOURCE_DIR}/templates/hello-car-python/test" -p "check.py")
    set_tests_properties(template_python PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen"
        TIMEOUT 180)
endif()
# The templates installed as frontends and run as the screen (frontendmanager.h)
if(Python3_Interpreter_FOUND)
    add_test(NAME templates_install
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests/templates" -p "check_install.py")
    set_tests_properties(templates_install PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen"
        TIMEOUT 300)
endif()
find_program(NODE_EXECUTABLE node)
if(NODE_EXECUTABLE)
    add_test(NAME template_js
        COMMAND ${NODE_EXECUTABLE} "${CMAKE_SOURCE_DIR}/templates/hello-car-js/test/check.mjs")
    set_tests_properties(template_js PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen"
        TIMEOUT 180)
endif()
if(GO_EXECUTABLE)
    add_test(NAME template_go
        COMMAND ${GO_EXECUTABLE} test ./...
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/templates/hello-car-go")
    set_tests_properties(template_go PROPERTIES
        ENVIRONMENT "OCTAVE_BIN=$<TARGET_FILE:octave>;QT_QPA_PLATFORM=offscreen;GOFLAGS=-mod=mod;GOMAXPROCS=4"
        TIMEOUT 300)
endif()
