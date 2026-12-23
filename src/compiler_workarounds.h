// Workarounds for one compiler's defects, kept in one place so they are easy to find
// and easy to remove.
//
// -----------------------------------------------------------------------------
// MSVC 14.52 and the string-bounding helpers
//
// `windows-2025` moved the Windows CI leg to MSVC 14.52.37025 (cl 19.52.37032). At /O2
// that compiler miscompiles the small helpers that bound a string to a schema
// `maxLength` and return it by value — `detail::within_schema_bounds` in
// `daw/tool_executor.h` and its siblings — once they are inlined into an aggregate,
// constructor, or `std::variant` initialiser. The caller receives a string whose
// small-string buffer holds garbage: error codes read as control characters, a
// described result loses its FX name, and some tests crash outright.
//
// The evidence that it is the optimizer and not the code, all from the reaper-extension
// spec's task 36 checkpoint:
//
//   - 14.52 Release fails. The same sources pass in a 14.52 Debug build, under clang-cl
//     with the same 14.52 STL, under 14.51, and on GCC and Apple Clang.
//   - The failure follows the inlining, not the spelling. With the helpers written as a
//     named `std::string`, `resize`, and return, 12 of 1,124 tests failed. Rewriting
//     the bodies to build the string once from `std::string_view::substr` spread it to
//     144, across the executor properties and the render, tempo, track structure, FX,
//     and item tools.
//
// So the helpers keep their plain bodies, and the two macros below take them out of the
// optimizer's hands instead: `SESH_AI_MSVC_NOINLINE` stops each one being inlined into
// the initialiser that miscompiles, and the optimization pair compiles the helper
// bodies themselves as a Debug build would. Both, rather than either, because the CI
// evidence cannot say which half of the inlined code is wrong, and the helpers are a
// copy and a length check each, so the cost of an unoptimised call is nothing a
// producer can measure. Callers are compiled exactly as before.
//
// `__declspec(noinline)` is accepted on an `inline` function and keeps its meaning:
// `inline` still gives the header definition its one-definition-rule linkage, and
// `noinline` stops the body being expanded at the call site. `#pragma optimize` has to
// appear outside any function and applies to the functions defined after it, which is
// why it is a pair placed around each helper rather than an attribute on it; `on`
// returns to whatever the command line's `/O` options asked for, so a Debug build stays
// a Debug build.
//
// Guarded to cl 19.52 and later, and never clang-cl (which defines `_MSC_VER` too):
// every other compiler sees empty macros and builds exactly what it did before.
//
// Remove all three once a fixed MSVC release is out and the Windows CI leg has passed
// on it with this header's macros defined empty.

#ifndef SESH_AI_COMPILER_WORKAROUNDS_H
#define SESH_AI_COMPILER_WORKAROUNDS_H

#if defined(_MSC_VER) && !defined(__clang__) && _MSC_VER >= 1952
	#define SESH_AI_MSVC_NOINLINE __declspec(noinline)
	#define SESH_AI_MSVC_OPTIMIZATION_OFF __pragma(optimize("", off))
	#define SESH_AI_MSVC_OPTIMIZATION_ON __pragma(optimize("", on))
#else
	#define SESH_AI_MSVC_NOINLINE
	#define SESH_AI_MSVC_OPTIMIZATION_OFF
	#define SESH_AI_MSVC_OPTIMIZATION_ON
#endif

#endif
