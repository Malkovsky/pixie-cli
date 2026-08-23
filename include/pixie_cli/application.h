#pragma once

#include <iosfwd>

namespace pixie_cli {

/**
 * Run the pixie command-line application.
 *
 * The stream parameters make the complete command surface testable without a
 * subprocess. The process entry point passes the standard streams directly.
 */
int Run(int argc,
        char** argv,
        std::istream& standard_input,
        std::ostream& standard_output,
        std::ostream& standard_error);

}  // namespace pixie_cli
