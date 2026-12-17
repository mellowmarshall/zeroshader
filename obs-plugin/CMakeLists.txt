include(GNUInstallDirs)

find_package(libobs QUIET)
if(NOT libobs_FOUND AND PkgConfig_FOUND)
    pkg_check_modules(OBS_PKG REQUIRED IMPORTED_TARGET libobs)
endif()
if(NOT libobs_FOUND AND NOT OBS_PKG_FOUND)
    message(FATAL_ERROR "libobs not found. Pass -DCMAKE_PREFIX_PATH=<obs-sdk> or install libobs-dev.")
endif()

add_library(obs-zeroshader MODULE obs_zeroshader.cpp)
set_target_properties(obs-zeroshader PROPERTIES PREFIX "")
target_link_libraries(obs-zeroshader PRIVATE zeroshader_core)

if(libobs_FOUND)
    target_link_libraries(obs-zeroshader PRIVATE OBS::libobs)
else()
    target_link_libraries(obs-zeroshader PRIVATE PkgConfig::OBS_PKG)
endif()

if(APPLE)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/macos/Info.plist.in"
        "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
        @ONLY
    )
    set_target_properties(obs-zeroshader PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION "plugin"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@executable_path/../Frameworks"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "com.mellowmarshall.obs-zeroshader"
    )
    add_custom_command(TARGET obs-zeroshader POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_CONTENT_DIR:obs-zeroshader>/Resources/models"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
            "$<TARGET_BUNDLE_CONTENT_DIR:obs-zeroshader>/Info.plist"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_SOURCE_DIR}/models/partface_v4.h264"
            "${CMAKE_SOURCE_DIR}/models/triplane_v3.h264"
            "$<TARGET_BUNDLE_CONTENT_DIR:obs-zeroshader>/Resources/models/"
        COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:obs-zeroshader>"
        COMMENT "Bundle 102 KB .h264 models and ad-hoc sign obs-zeroshader.plugin"
    )
    install(TARGETS obs-zeroshader LIBRARY DESTINATION .)
elseif(WIN32)
    set_target_properties(obs-zeroshader PROPERTIES OUTPUT_NAME "obs-zeroshader")
    install(TARGETS obs-zeroshader
        RUNTIME DESTINATION "obs-zeroshader/bin/64bit"
        LIBRARY DESTINATION "obs-zeroshader/bin/64bit"
    )
    install(FILES
        "${CMAKE_SOURCE_DIR}/models/partface_v4.h264"
        "${CMAKE_SOURCE_DIR}/models/triplane_v3.h264"
        DESTINATION "obs-zeroshader/data/models"
    )
else()
    install(TARGETS obs-zeroshader LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins")
    install(FILES
        "${CMAKE_SOURCE_DIR}/models/partface_v4.h264"
        "${CMAKE_SOURCE_DIR}/models/triplane_v3.h264"
        DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/obs/obs-plugins/obs-zeroshader/models"
    )
endif()
