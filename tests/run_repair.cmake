# One end-to-end case of `hydrogen repair` and `hydrogen undo`: a project
# with compile errors written to a fresh directory, hydrogen run on it, and
# its exit code, output and files held to what is expected. Run by CTest:
#
#   cmake -DHYDROGEN=<exe> -DCASE=<name> -DEXPECT=<code> -DWORK=<dir>
#         [-DGXX=<g++>] [-DCLANGXX=<clang++>] [-DCAR=<clang-apply-replacements>] -P run_repair.cmake
#
# Standard input is a file, never a terminal: a session's answers are fed
# through --prompt.

set(dir "${WORK}/${CASE}")
file(REMOVE_RECURSE "${dir}")
file(MAKE_DIRECTORY "${dir}/src" "${dir}/include" "${dir}/build")

# Files with LF line ends, compared byte for byte.
function(exact path content)
  file(CONFIGURE OUTPUT "${path}" CONTENT "${content}" @ONLY NEWLINE_STYLE UNIX)
endfunction()

function(same path content what)
  exact("${dir}/expected.bin" "${content}")
  file(SHA256 "${path}" got)
  file(SHA256 "${dir}/expected.bin" want)
  if(NOT got STREQUAL want)
    file(READ "${path}" text)
    message(FATAL_ERROR "${CASE}: ${what}: ${path} holds\n${text}")
  endif()
endfunction()

function(has text what)
  string(FIND "${out}" "${text}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "${CASE}: the output does not say ${what} (\"${text}\")\n${out}${err}")
  endif()
endfunction()

function(compdb compiler)
  set(entries "")
  foreach(src IN LISTS ARGN)
    if(NOT entries STREQUAL "")
      string(APPEND entries ",\n")
    endif()
    string(APPEND entries "  {\"directory\": \"${dir}/build\", \"file\": \"${dir}/src/${src}\", \"arguments\": "
                          "[\"${compiler}\", \"-std=c++23\", \"-c\", \"${dir}/src/${src}\", \"-o\", \"${src}.o\"]}")
  endforeach()
  file(WRITE "${dir}/build/compile_commands.json" "[\n${entries}\n]\n")
endfunction()

function(run)
  set(input "")
  if(DEFINED answers)
    set(input "${answers}")
  endif()
  file(WRITE "${dir}/input.txt" "${input}")
  execute_process(COMMAND "${HYDROGEN}" ${ARGN} INPUT_FILE "${dir}/input.txt" OUTPUT_VARIABLE o ERROR_VARIABLE e
                  RESULT_VARIABLE c)
  set(out "${o}" PARENT_SCOPE)
  set(err "${e}" PARENT_SCOPE)
  set(code "${c}" PARENT_SCOPE)
endfunction()

# Six errors of six kinds, and a unit that compiles, whose object must not change.
set(seeded "#include <cstdio>

int sum(const std::vector<int>& v) {
    int total = 0;
    for (int x : v) {
        total += x
    }
    return totl;
}

int twice(Point* p) {
    return p.x + helper(p->y);
}

int main() {
    std::printf(\"%d\\n\", sum({1, 2, 3});
    return 0;
}
")
set(repaired "#include <cstdio>
#include <vector>
#include \"../include/util.hpp\"

int sum(const std::vector<int>& v) {
    int total = 0;
    for (int x : v) {
        total += x;
    }
    return total;
}

int twice(Point* p) {
    return p->x + helper(p->y);
}

int main() {
    std::printf(\"%d\\n\", sum({1, 2, 3}));
    return 0;
}
")
function(seed compiler)
  exact("${dir}/include/util.hpp" "#pragma once\nint helper(int x);\nstruct Point {\n    int x;\n    int y;\n};\n")
  exact("${dir}/src/util.cpp" "#include \"../include/util.hpp\"\nint helper(int x) { return x * 2; }\n")
  exact("${dir}/src/main.cpp" "${seeded}")
  compdb("${compiler}" main.cpp util.cpp)
endfunction()

# Two headers that declare the name: two repairs, equally good.
function(seed_ambiguous)
  exact("${dir}/src/a.hpp" "#pragma once\nstruct Config { int level; };\n")
  exact("${dir}/src/b.hpp" "#pragma once\nstruct Config { int level; int extra; };\n")
  exact("${dir}/src/main.cpp" "int run(Config c) { return c.level; }\n")
  compdb("${GXX}" main.cpp)
endfunction()

set(build --build "${dir}/build")
set(code 0)

if(CASE STREQUAL "repair_fix" OR CASE STREQUAL "repair_clang_fix")
  # --fix: every error repaired, the receipt holds, undo puts the file back.
  if(CASE STREQUAL "repair_fix")
    seed("${GXX}")
  else()
    seed("${CLANGXX}")
  endif()
  run(repair "${dir}" ${build} --fix)
  if(NOT code EQUAL 1)
    message(FATAL_ERROR "${CASE}: repair exited ${code}, not 1\n${out}${err}")
  endif()
  same("${dir}/src/main.cpp" "${repaired}" "the repaired file")
  has("0 after" "that no error is left")
  has("every unit that compiled before compiles to the same object" "that util.cpp's object is unchanged")
  has("[hydrogen-repair-" "each candidate's check name, as clang-tidy names checks")
  run(verify "${dir}/.hydrogen-receipt.json")
  if(NOT code EQUAL 0)
    message(FATAL_ERROR "${CASE}: verify exited ${code}\n${out}${err}")
  endif()
  run(undo "${dir}")
  same("${dir}/src/main.cpp" "${seeded}" "the file undo put back")
  if(EXISTS "${dir}/.hydrogen-receipt.json" OR EXISTS "${dir}/.hydrogen-undo")
    message(FATAL_ERROR "${CASE}: undo left the receipt or the backup")
  endif()
  # The same with the database in the directory itself, as a build made in
  # the source tree leaves it, and its commands run from there.
  file(READ "${dir}/build/compile_commands.json" db)
  string(REPLACE "\"directory\": \"${dir}/build\"" "\"directory\": \"${dir}\"" db "${db}")
  file(WRITE "${dir}/compile_commands.json" "${db}")
  file(REMOVE_RECURSE "${dir}/build")
  run(repair "${dir}" --build "${dir}" --fix)
  if(NOT code EQUAL 1)
    message(FATAL_ERROR "${CASE}: repair with the database in the directory exited ${code}, not 1\n${out}${err}")
  endif()
  same("${dir}/src/main.cpp" "${repaired}" "the file repaired with the database in the directory")
  run(check "${dir}" --build "${dir}" --no-input)
  if(NOT code EQUAL 0)
    message(FATAL_ERROR "${CASE}: check with the database in the directory exited ${code}, not 0\n${out}${err}")
  endif()
elseif(CASE STREQUAL "repair_session")
  # A number alone does nothing; yes takes; undo takes it back and asks
  # again; accept all takes the rest; only write writes.
  seed("${GXX}")
  set(answers "2\nyes\nundo\nyes\naccept all\nwrite\n")
  run(repair "${dir}" ${build} --prompt)
  same("${dir}/src/main.cpp" "${repaired}" "the file the session wrote")
  has("a number alone does nothing: type pick 2" "what a bare number is")
  has("undone: repair 1" "that the repair was undone")
  has("ready to write 1 file" "what will be written")
  has("     | ^" "a fix-it in clang's layout")
  file(READ "${dir}/.hydrogen-receipt.json" receipt)
  if(NOT receipt MATCHES "\"decision\": \"undone\"" OR NOT receipt MATCHES "\"decision\": \"auto\"")
    message(FATAL_ERROR "${CASE}: the receipt does not record the undone and the accepted-all repairs\n${receipt}")
  endif()
elseif(CASE STREQUAL "repair_ambiguous_fix")
  # --fix does not choose between two that hold equally well.
  seed_ambiguous()
  run(repair "${dir}" ${build} --fix)
  same("${dir}/src/main.cpp" "int run(Config c) { return c.level; }\n" "the file --fix left")
  has("note: ambiguous:" "that the repair is ambiguous")
  has("1 ambiguous left" "the ambiguous one in the count")
  if(EXISTS "${dir}/.hydrogen-undo")
    message(FATAL_ERROR "${CASE}: a backup without a file written")
  endif()
elseif(CASE STREQUAL "repair_ambiguous_pick")
  # yes is refused when two hold; pick 2 takes the second.
  seed_ambiguous()
  set(answers "yes\npick 3\npick 2\nwrite\n")
  run(repair "${dir}" ${build} --prompt)
  same("${dir}/src/main.cpp" "#include \"b.hpp\"\nint run(Config c) { return c.level; }\n" "the file after pick 2")
  has("yes takes one repair, and 2 hold equally well" "why yes is refused")
  has("there is no candidate 3" "that pick 3 is not a candidate")
elseif(CASE STREQUAL "repair_quit")
  # quit after a repair is taken is asked twice; nothing is written.
  seed("${GXX}")
  set(answers "yes\nquit\nquit\n")
  run(repair "${dir}" ${build} --prompt)
  same("${dir}/src/main.cpp" "${seeded}" "the file after quit")
  has("type quit again" "that quit is asked twice")
  has("no file written, no receipt" "that nothing was written")
elseif(CASE STREQUAL "repair_quit_cancelled")
  # Anything but quit after the first quit carries on.
  seed("${GXX}")
  set(answers "yes\nquit\nno\naccept all\nwrite\n")
  run(repair "${dir}" ${build} --prompt)
  has("quit not confirmed: carrying on" "that the quit was cancelled")
  has("1 file written" "that the session went on to write")
elseif(CASE STREQUAL "repair_input_ends")
  # The end of input is quit: nothing written.
  seed("${GXX}")
  set(answers "yes\n")
  run(repair "${dir}" ${build} --prompt)
  same("${dir}/src/main.cpp" "${seeded}" "the file after the input ended")
  has("the input ended: quit, nothing written" "what the end of input is")
  if(EXISTS "${dir}/.hydrogen-receipt.json")
    message(FATAL_ERROR "${CASE}: a receipt after quit")
  endif()
elseif(CASE STREQUAL "repair_write_word")
  # Only the word write writes: yes, ok and an empty line do not.
  seed("${GXX}")
  set(answers "accept all\nyes\nok\n\n")
  run(repair "${dir}" ${build} --prompt)
  same("${dir}/src/main.cpp" "${seeded}" "the file without the word write")
  has("only the word write writes the files" "that yes is not write")
elseif(CASE STREQUAL "repair_report")
  # --no-input: found, tried and shown; nothing taken, nothing written.
  seed("${GXX}")
  run(repair "${dir}" ${build} --no-input)
  same("${dir}/src/main.cpp" "${seeded}" "the file --no-input left")
  file(READ "${dir}/.hydrogen-receipt.json" receipt)
  if(NOT receipt MATCHES "\"decision\": \"not-asked\"" OR EXISTS "${dir}/.hydrogen-undo")
    message(FATAL_ERROR "${CASE}: the receipt or the backup is not what --no-input leaves\n${receipt}")
  endif()
elseif(CASE STREQUAL "repair_export")
  # --export-fixes: clang-tidy's document. Applied by clang-apply-replacements
  # to the files as they were, it gives the bytes Hydrogen wrote.
  seed("${GXX}")
  file(MAKE_DIRECTORY "${dir}/fixes")
  run(repair "${dir}" ${build} --fix "--export-fixes=${dir}/fixes/repair.yaml")
  set(fix_code ${code})
  has("exported 1 fix in clang-tidy's form" "that the export was written")
  file(READ "${dir}/fixes/repair.yaml" yaml)
  if(NOT yaml MATCHES "DiagnosticName:  \"hydrogen-repair\"" OR NOT yaml MATCHES "ReplacementText: \"#include <vector>\\\\n")
    message(FATAL_ERROR "${CASE}: the export is not clang-tidy's form\n${yaml}")
  endif()
  run(undo "${dir}")
  if(CAR)
    execute_process(COMMAND "${CAR}" "${dir}/fixes" RESULT_VARIABLE car_code OUTPUT_VARIABLE car_out ERROR_VARIABLE car_err)
    if(NOT car_code EQUAL 0)
      message(FATAL_ERROR "${CASE}: clang-apply-replacements exited ${car_code}\n${car_out}${car_err}")
    endif()
    same("${dir}/src/main.cpp" "${repaired}" "the file clang-apply-replacements wrote")
  endif()
  set(code ${fix_code})
elseif(CASE STREQUAL "repair_undo_changed")
  # undo does not put a file back over what changed since.
  seed("${GXX}")
  run(repair "${dir}" ${build} --fix)
  file(READ "${dir}/src/main.cpp" now)
  exact("${dir}/src/main.cpp" "${now}// edited after\n")
  run(undo "${dir}")
  same("${dir}/src/main.cpp" "${repaired}// edited after\n" "the file undo refused to put back")
  has("changed since the repair wrote it" "why undo refused")
elseif(CASE STREQUAL "repair_usage")
  seed("${GXX}")
  run(repair "${dir}")
  if(NOT code EQUAL 3)
    message(FATAL_ERROR "${CASE}: without --build, exited ${code}, not 3")
  endif()
  run(repair "${dir}" ${build} --fix --prompt)
  if(NOT code EQUAL 3)
    message(FATAL_ERROR "${CASE}: --fix with --prompt exited ${code}, not 3")
  endif()
  run(undo "${dir}")
  if(NOT code EQUAL 2)
    message(FATAL_ERROR "${CASE}: undo with nothing to undo exited ${code}, not 2")
  endif()
  run(repair "${dir}" ${build} --auto)
else()
  message(FATAL_ERROR "no case ${CASE}")
endif()

if(NOT code EQUAL EXPECT)
  message(FATAL_ERROR "${CASE}: exited ${code}, expected ${EXPECT}\n--- stdout\n${out}--- stderr\n${err}")
endif()
