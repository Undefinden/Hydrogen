# The release's assets from a build: the executable under its release name,
# beside it the checksum file `hydrogen update` reads, and the document that
# names them both.
#
#   cmake -DBUILD=<build dir> -DDIST=<output dir> -P tools/package.cmake
#
# Writes <DIST>/hydrogen-windows-x86_64.exe,
# <DIST>/hydrogen-windows-x86_64.exe.sha256 ("<hex>  <name>", one line, LF) and
# <DIST>/latest.json, for the address the build was configured to read
# (HYDROGEN_UPDATE_URL). A build with no update channel is not a release, and
# is refused.

if(NOT DEFINED BUILD OR NOT DEFINED DIST)
  message(FATAL_ERROR "package: BUILD and DIST are required")
endif()
set(name hydrogen-windows-x86_64.exe)
if(NOT EXISTS "${BUILD}/hydrogen.exe")
  message(FATAL_ERROR "package: no ${BUILD}/hydrogen.exe")
endif()

foreach(v URL REPO)
  file(STRINGS "${BUILD}/CMakeCache.txt" line REGEX "^HYDROGEN_UPDATE_${v}:")
  string(REGEX REPLACE "^[^=]*=" "" ${v} "${line}")
  if("${${v}}" STREQUAL "")
    message(FATAL_ERROR "package: ${BUILD} was configured without HYDROGEN_UPDATE_${v}")
  endif()
endforeach()
file(STRINGS "${BUILD}/CMakeCache.txt" line REGEX "^CMAKE_PROJECT_VERSION:")
string(REGEX REPLACE "^[^=]*=" "" version "${line}")
if(NOT version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "package: no version in ${BUILD}/CMakeCache.txt")
endif()

file(MAKE_DIRECTORY "${DIST}")
file(COPY_FILE "${BUILD}/hydrogen.exe" "${DIST}/${name}")
file(SHA256 "${DIST}/${name}" sum)
file(CONFIGURE OUTPUT "${DIST}/${name}.sha256" CONTENT "${sum}  ${name}\n" @ONLY NEWLINE_STYLE UNIX)
set(base "https://github.com/${REPO}/releases/download/v${version}")
file(CONFIGURE OUTPUT "${DIST}/latest.json" CONTENT "{
  \"tag_name\": \"v${version}\",
  \"html_url\": \"https://github.com/${REPO}/releases/tag/v${version}\",
  \"assets\": [
    {
      \"name\": \"${name}\",
      \"browser_download_url\": \"${base}/${name}\"
    },
    {
      \"name\": \"${name}.sha256\",
      \"browser_download_url\": \"${base}/${name}.sha256\"
    }
  ]
}
" @ONLY NEWLINE_STYLE UNIX)
message(STATUS "${name}: ${sum}")
message(STATUS "latest.json: v${version}, for ${URL}")
