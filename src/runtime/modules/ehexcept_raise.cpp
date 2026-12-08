/* The guest's C++ throws, raised as real exceptions.
 *
 * This is the only C++ in the runtime, and it is here because a `throw` cannot be
 * written in C: the object it raises has to be a `std::regex_error`, with that
 * class's vtable and `std::string` member, or the guest's own `catch` clause and
 * cleanup cannot match and destroy it. Everything else about the mechanism lives
 * in ehexcept.c, which forwards the guest's imported ABI entry points to the host
 * runtime of the same name and registers the guest's `.eh_frame` with the host
 * unwinder.
 *
 * The type_info name is what the guest's handler is matched on: `std::regex_error`
 * is `St11regex_error` on both sides of this boundary, so the host object matches
 * the guest's LSDA type entry by name.
 *
 * A throw that leaves the guest frames ends in `std::terminate`, which is what a
 * PS4 does as well; the terminate output is libstdc++'s own, and the harness's
 * SIGABRT report adds the guest frame chain through the unwinder (ehexcept.c).
 */
#include <regex>

extern "C" void p2_raise_regex_error(int code)
{
    throw std::regex_error(static_cast<std::regex_constants::error_type>(code));
}
