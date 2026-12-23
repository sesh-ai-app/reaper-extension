# Applies a unified diff to a fetched source tree, in CMake alone.
#
# Run as a FetchContent PATCH_COMMAND, through `cmake -P`:
#
#   cmake -DSESH_AI_PATCH_FILE=<patch>
#         -DSESH_AI_PATCH_SOURCE_DIRECTORY=<tree>
#         -DSESH_AI_PATCH_EXPECTED_SHA256=<digest of the patch>
#         -P cmake/ApplySourcePatch.cmake
#
# ---------------------------------------------------------------------------
# Why not `patch -p1` or `git apply`
#
# Neither is on every machine that builds this. `patch` is on macOS and on Ubuntu,
# and not on a Windows machine unless Git for Windows happens to have put one on the
# PATH, which the windows-2025 runner does not. `git apply` needs a git the build
# otherwise does not: the Socket.IO client is fetched as an archive, not cloned. CMake
# is the one tool all four CI legs and every contributor's machine have, so the patch
# is applied by CMake.
#
# ---------------------------------------------------------------------------
# Stricter than `patch`, deliberately
#
# Each hunk's old text, context and removed lines together, must occur exactly once
# in the file, starting at the beginning of a line, and is replaced by the hunk's new
# text. There is no fuzz and no offset search beyond that. A hunk that matches
# nowhere, or in more than one place, stops the configure and names the hunk. That is
# what makes "the patch no longer applies" a configure failure rather than a quietly
# different library when the pin moves. Line numbers in the hunk headers are not used
# to place the hunk; the counts in them are checked, so a hand-edited hunk with the
# wrong counts is refused too.
#
# Text before the first file header is a description and is ignored, as `patch`
# ignores it. `\ No newline at end of file` is refused, because no hunk here needs it.
# Carriage returns in the patch are dropped, so a CRLF checkout of it still applies to
# the LF sources in the archive.
#
# Every file is checked before any is written, so a patch that fails part-way leaves
# the tree as it was.
#
# ---------------------------------------------------------------------------
# Applying it twice is safe
#
# The first application keeps each patched file's original beside it, as
# `<file>.sesh-ai-pristine`, and every later application starts from that copy rather
# than from the file. FetchContent re-runs the patch step when the command changes,
# and the command carries the patch's SHA-256, so editing the patch re-runs the step
# on a tree the previous version already patched. Starting from the pristine copy is
# what lets that work instead of failing on text the last run changed. A fresh
# extraction removes both files, and the next run keeps a new copy.
cmake_minimum_required(VERSION 3.21)

if(NOT SESH_AI_PATCH_FILE OR NOT SESH_AI_PATCH_SOURCE_DIRECTORY)
	message(FATAL_ERROR
		"Sesh AI extension: ApplySourcePatch.cmake needs -DSESH_AI_PATCH_FILE=<patch> and "
		"-DSESH_AI_PATCH_SOURCE_DIRECTORY=<source tree>."
	)
endif()

if(NOT EXISTS "${SESH_AI_PATCH_FILE}")
	message(FATAL_ERROR "Sesh AI extension: the patch ${SESH_AI_PATCH_FILE} does not exist.")
endif()

if(SESH_AI_PATCH_EXPECTED_SHA256)
	file(SHA256 "${SESH_AI_PATCH_FILE}" patch_digest)

	if(NOT patch_digest STREQUAL SESH_AI_PATCH_EXPECTED_SHA256)
		message(FATAL_ERROR
			"Sesh AI extension: ${SESH_AI_PATCH_FILE} changed after configuration read it "
			"(SHA-256 ${patch_digest}, configured with ${SESH_AI_PATCH_EXPECTED_SHA256}). "
			"Configure again."
		)
	endif()
endif()

get_filename_component(patch_name "${SESH_AI_PATCH_FILE}" NAME)

file(READ "${SESH_AI_PATCH_FILE}" patch_text)
string(REPLACE "\r" "" patch_text "${patch_text}")
string(LENGTH "${patch_text}" patch_length)

# preamble: before the first `+++`. file: inside a file, between hunks. hunk: reading
# the lines of one hunk.
set(parse_state "preamble")
set(patched_file_count 0)
set(applied_hunk_count 0)
set(line_number 0)
set(cursor 0)

# The patched text of each file is held in its own variable, named by index, rather
# than in a list: C++ is full of semicolons, and a CMake list would split on them.
set(patched_targets "")

function(sesh_ai_patch_fail reason)
	message(FATAL_ERROR
		"Sesh AI extension: ${patch_name} does not apply to ${SESH_AI_PATCH_SOURCE_DIRECTORY}: "
		"${reason} The patch must be re-checked against the pinned commit. See DEPENDENCIES.md, "
		"\"The certificate patch\"."
	)
endfunction()

# Replaces the one occurrence of the hunk's old text in the current file.
macro(sesh_ai_apply_hunk)
	if(hunk_old_text STREQUAL "")
		sesh_ai_patch_fail("the hunk at line ${hunk_line_number} has no context to place it by.")
	endif()

	string(FIND "${current_file_text}" "${hunk_old_text}" match_position)

	if(match_position EQUAL -1)
		sesh_ai_patch_fail(
			"the hunk at line ${hunk_line_number} does not match ${current_relative_path}."
		)
	endif()

	if(match_position GREATER 0)
		math(EXPR preceding_position "${match_position} - 1")
		string(SUBSTRING "${current_file_text}" ${preceding_position} 1 preceding_character)

		if(NOT preceding_character STREQUAL "\n")
			sesh_ai_patch_fail(
				"the hunk at line ${hunk_line_number} matches ${current_relative_path} only "
				"part-way through a line."
			)
		endif()
	endif()

	math(EXPR following_position "${match_position} + 1")
	string(SUBSTRING "${current_file_text}" ${following_position} -1 following_text)
	string(FIND "${following_text}" "${hunk_old_text}" second_match_position)

	if(NOT second_match_position EQUAL -1)
		sesh_ai_patch_fail(
			"the hunk at line ${hunk_line_number} matches ${current_relative_path} in more than "
			"one place."
		)
	endif()

	string(LENGTH "${hunk_old_text}" old_text_length)
	math(EXPR suffix_position "${match_position} + ${old_text_length}")
	string(SUBSTRING "${current_file_text}" 0 ${match_position} text_before_hunk)
	string(SUBSTRING "${current_file_text}" ${suffix_position} -1 text_after_hunk)
	set(current_file_text "${text_before_hunk}${hunk_new_text}${text_after_hunk}")

	math(EXPR applied_hunk_count "${applied_hunk_count} + 1")
	set(parse_state "file")
endmacro()

# Keeps the current file's patched text for writing once every file has applied.
macro(sesh_ai_finish_file)
	if(DEFINED current_target)
		set(patched_text_${patched_file_count} "${current_file_text}")
		list(APPEND patched_targets "${current_target}")
		math(EXPR patched_file_count "${patched_file_count} + 1")
		unset(current_target)
	endif()
endmacro()

while(cursor LESS patch_length)
	string(SUBSTRING "${patch_text}" ${cursor} -1 remaining_text)
	string(FIND "${remaining_text}" "\n" newline_position)

	if(newline_position EQUAL -1)
		set(line "${remaining_text}")
		set(cursor ${patch_length})
	else()
		string(SUBSTRING "${remaining_text}" 0 ${newline_position} line)
		math(EXPR cursor "${cursor} + ${newline_position} + 1")
	endif()

	math(EXPR line_number "${line_number} + 1")
	string(LENGTH "${line}" line_length)
	string(SUBSTRING "${line}" 0 1 line_marker)

	if(parse_state STREQUAL "hunk")
		if(line_length GREATER 0)
			string(SUBSTRING "${line}" 1 -1 line_body)
		else()
			set(line_body "")
		endif()

		# An empty line inside a hunk is an empty context line whose leading space
		# was lost, which some editors do. Treated as context, which is what it is.
		if(line_length EQUAL 0 OR line_marker STREQUAL " ")
			string(APPEND hunk_old_text "${line_body}\n")
			string(APPEND hunk_new_text "${line_body}\n")
			math(EXPR hunk_old_seen "${hunk_old_seen} + 1")
			math(EXPR hunk_new_seen "${hunk_new_seen} + 1")
		elseif(line_marker STREQUAL "-")
			string(APPEND hunk_old_text "${line_body}\n")
			math(EXPR hunk_old_seen "${hunk_old_seen} + 1")
		elseif(line_marker STREQUAL "+")
			string(APPEND hunk_new_text "${line_body}\n")
			math(EXPR hunk_new_seen "${hunk_new_seen} + 1")
		elseif(line_marker STREQUAL "\\")
			sesh_ai_patch_fail("line ${line_number} is a \"no newline at end of file\" marker, which this applier does not support.")
		else()
			sesh_ai_patch_fail("line ${line_number} ends the hunk at line ${hunk_line_number} before its counts are met.")
		endif()

		if(hunk_old_seen GREATER hunk_old_count OR hunk_new_seen GREATER hunk_new_count)
			sesh_ai_patch_fail("the hunk at line ${hunk_line_number} is longer than its header says.")
		endif()

		if(hunk_old_seen EQUAL hunk_old_count AND hunk_new_seen EQUAL hunk_new_count)
			sesh_ai_apply_hunk()
		endif()

		continue()
	endif()

	if(line MATCHES "^\\+\\+\\+ ([^\t]+)")
		sesh_ai_finish_file()

		# -p1: drop the first path component, `b/`.
		set(header_path "${CMAKE_MATCH_1}")
		string(FIND "${header_path}" "/" first_separator)

		if(first_separator EQUAL -1)
			sesh_ai_patch_fail("line ${line_number} names ${header_path}, which has no leading component to strip.")
		endif()

		math(EXPR relative_path_start "${first_separator} + 1")
		string(SUBSTRING "${header_path}" ${relative_path_start} -1 current_relative_path)

		set(current_target "${SESH_AI_PATCH_SOURCE_DIRECTORY}/${current_relative_path}")
		set(pristine_copy "${current_target}.sesh-ai-pristine")

		if(EXISTS "${pristine_copy}")
			file(READ "${pristine_copy}" current_file_text)
		elseif(EXISTS "${current_target}")
			file(READ "${current_target}" current_file_text)
			file(COPY_FILE "${current_target}" "${pristine_copy}")
		else()
			sesh_ai_patch_fail("${current_relative_path} does not exist.")
		endif()

		set(parse_state "file")
	elseif(line MATCHES "^@@ -([0-9]+)(,([0-9]+))? \\+([0-9]+)(,([0-9]+))? @@")
		if(parse_state STREQUAL "preamble")
			sesh_ai_patch_fail("line ${line_number} starts a hunk before any file header.")
		endif()

		if(CMAKE_MATCH_2 STREQUAL "")
			set(hunk_old_count 1)
		else()
			set(hunk_old_count "${CMAKE_MATCH_3}")
		endif()

		if(CMAKE_MATCH_5 STREQUAL "")
			set(hunk_new_count 1)
		else()
			set(hunk_new_count "${CMAKE_MATCH_6}")
		endif()

		set(hunk_line_number ${line_number})
		set(hunk_old_text "")
		set(hunk_new_text "")
		set(hunk_old_seen 0)
		set(hunk_new_seen 0)
		set(parse_state "hunk")
	endif()

	# Anything else outside a hunk, the description and `---` headers included, is
	# not part of what is applied.
endwhile()

if(parse_state STREQUAL "hunk")
	sesh_ai_patch_fail("the patch ends inside the hunk at line ${hunk_line_number}.")
endif()

sesh_ai_finish_file()

if(applied_hunk_count EQUAL 0)
	sesh_ai_patch_fail("it contains no hunks.")
endif()

set(write_index 0)

foreach(patched_target IN LISTS patched_targets)
	file(WRITE "${patched_target}" "${patched_text_${write_index}}")
	math(EXPR write_index "${write_index} + 1")
endforeach()

message(STATUS
	"Sesh AI extension: applied ${patch_name}, ${applied_hunk_count} hunks to ${patched_file_count} "
	"files."
)
