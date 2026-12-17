find_package(libobs QUIET)
if(NOT libobs_FOUND AND PkgConfig_FOUND)
    pkg_check_modules(OBS_PKG REQUIRED IMPORTED_TARGET libobs)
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
    set_target_properties(obs-zeroshader PROPERTIES SUFFIX ".so")
endif()

install(TARGETS obs-zeroshader LIBRARY DESTINATION lib/obs-plugins)
install(FILES
    "${CMAKE_SOURCE_DIR}/models/partface_v4.h264"
    "${CMAKE_SOURCE_DIR}/models/triplane_v3.h264"
    DESTINATION share/obs/obs-plugins/obs-zeroshader/models
)
