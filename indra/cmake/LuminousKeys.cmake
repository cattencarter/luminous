# -*- cmake -*-
# <Luminous> The keys a Luminous build takes from outside the repository.
#
# Each key lives in a file of its own in internal/, a folder beside the source
# that is never part of the repository. Every such key is read with
# luminous_key_lines() and named with luminous_key(), so that one list,
# luminous-keys.txt in the build folder, says which keys the build must hold.
# luminous/scripts/check-keys.sh reads that list, and
# luminous/scripts/sign-mac.sh refuses to sign an app that lacks a key on it.
# A new key comes under the same check by its luminous_key() line alone.

include_guard()

# luminous_key_lines(<out> <file name>)
# Sets <out> to the lines of internal/<file name>: the file beside this
# source, or, as a git worktree has no internal/ of its own, the one beside
# the checkout the worktree belongs to. Empty when neither is there.
function(luminous_key_lines out_var file_name)
  set(candidates "${CMAKE_SOURCE_DIR}/../internal/${file_name}")
  find_package(Git QUIET)
  if (GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --path-format=absolute --git-common-dir
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE git_common
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE git_result)
    if (git_result EQUAL 0 AND NOT "${git_common}" STREQUAL "")
      get_filename_component(main_checkout "${git_common}" DIRECTORY)
      list(APPEND candidates "${main_checkout}/internal/${file_name}")
    endif ()
  endif ()
  set(lines "")
  foreach (candidate IN LISTS candidates)
    if ("${lines}" STREQUAL "" AND EXISTS "${candidate}")
      file(STRINGS "${candidate}" lines)
    endif ()
  endforeach ()
  set(${out_var} "${lines}" PARENT_SCOPE)
endfunction()

# luminous_keys_begin()
# Starts the build's key list afresh. Called once, before the first key.
function(luminous_keys_begin)
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/luminous-keys.txt" "")
endfunction()

# luminous_key(<label> <header> <define> <text|set> <value> <without> <where>)
# Puts one key on the build's list: <header>, generated in the build folder,
# defines <define> to <value>. `text` says the value stands in the program as
# text, so the check looks for it there too; `set` says it does not, and the
# check goes by the header alone. An empty <value> gives a warning that says
# what the build cannot do (<without>) and where the key belongs (<where>).
# The value is never printed.
function(luminous_key label header define mode value without where)
  file(APPEND "${CMAKE_CURRENT_BINARY_DIR}/luminous-keys.txt" "${header} ${define} ${mode} ${label}\n")
  if ("${value}" STREQUAL "")
    message(WARNING "Luminous: no ${label}, so ${without}. Put it in ${where} and configure again. "
                    "luminous/scripts/sign-mac.sh does not sign a build without it.")
  else ()
    message(STATUS "Luminous: ${label} found")
  endif ()
endfunction()

# luminous_flickr_key()
# Sets FLICKR_API_KEY and FLICKR_API_SECRET for exoflickrkeys.h.in from
# internal/flickr-key: Luminous's own app key on its first line and the secret
# on its second. They take the place of Variables.cmake's. Without the file
# both are empty, and Flickr cannot sign in.
function(luminous_flickr_key)
  set(key "")
  set(secret "")
  luminous_key_lines(lines flickr-key)
  list(LENGTH lines line_count)
  if (line_count GREATER_EQUAL 2)
    list(GET lines 0 key)
    list(GET lines 1 secret)
    string(REGEX REPLACE "[^0-9a-f]" "" key "${key}")
    string(REGEX REPLACE "[^0-9a-f]" "" secret "${secret}")
  endif ()
  set(where "internal/flickr-key (the key on the first line, the secret on the second)")
  luminous_key("Flickr key" exoflickrkeys.h EXO_FLICKR_API_KEY text "${key}" "Flickr cannot sign in" "${where}")
  luminous_key("Flickr secret" exoflickrkeys.h EXO_FLICKR_API_SECRET set "${secret}" "Flickr cannot sign in"
               "${where}")
  set(FLICKR_API_KEY "${key}" PARENT_SCOPE)
  set(FLICKR_API_SECRET "${secret}" PARENT_SCOPE)
endfunction()

# luminous_bug_report_key()
# Sets LUMINOUS_BUG_REPORT_KEY for luminousbugreportkey.h.in, unless it was
# given to CMake itself (-D): the environment's LUMINOUS_BUG_REPORT_KEY, or
# the first line of internal/bug-report-key. Empty: the build cannot send
# reports, and Report a Bug says so.
function(luminous_bug_report_key)
  if (DEFINED LUMINOUS_BUG_REPORT_KEY)
    set(key "${LUMINOUS_BUG_REPORT_KEY}")
  else ()
    set(key "$ENV{LUMINOUS_BUG_REPORT_KEY}")
    if ("${key}" STREQUAL "")
      luminous_key_lines(lines bug-report-key)
      if (NOT "${lines}" STREQUAL "")
        list(GET lines 0 key)
      endif ()
    endif ()
  endif ()
  string(STRIP "${key}" key)
  string(REGEX REPLACE "[^A-Za-z0-9_.-]" "" key "${key}")
  luminous_key("bug report key" luminousbugreportkey.h LUMINOUS_BUG_REPORT_KEY text "${key}"
               "Report a Bug cannot send" "internal/bug-report-key or LUMINOUS_BUG_REPORT_KEY")
  set(LUMINOUS_BUG_REPORT_KEY "${key}" PARENT_SCOPE)
endfunction()
# </Luminous>
