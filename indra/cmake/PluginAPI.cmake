# -*- cmake -*-

if (NOT DARWIN)
  include(OpenGL) # [Viewer Lab] the plugins link OpenGL on Windows and Linux only (below)
endif (NOT DARWIN)

add_library( ll::pluginlibraries INTERFACE IMPORTED )

if (WINDOWS)
  target_link_libraries( ll::pluginlibraries INTERFACE
      wsock32
      ws2_32
      psapi
      netapi32
      advapi32
      user32
      )
endif (WINDOWS)

# [Viewer Lab] No plugin calls GL on macOS, so the plugins there do not link OpenGL.
if (NOT DARWIN)
  target_link_libraries( ll::pluginlibraries INTERFACE OpenGL::GL)
endif (NOT DARWIN)

target_include_directories( ll::pluginlibraries INTERFACE ${CMAKE_SOURCE_DIR}/llimage ${CMAKE_SOURCE_DIR}/llrender)
