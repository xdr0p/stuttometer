#pragma once

#include <ios>
#include <ostream>

namespace stuttometer {

/**
 * @brief RAII guard that saves and restores a std::ostream's formatting flags and precision.
 */
class StreamStateRestorer {
public:
    explicit StreamStateRestorer(std::ostream& os)
        : os_(os)
        , flags_(os.flags())
        , prec_(os.precision()) {}

    ~StreamStateRestorer() {
        os_.flags(flags_);
        os_.precision(prec_);
    }

    StreamStateRestorer(const StreamStateRestorer&) = delete;
    StreamStateRestorer& operator=(const StreamStateRestorer&) = delete;
    StreamStateRestorer(StreamStateRestorer&&) = delete;
    StreamStateRestorer& operator=(StreamStateRestorer&&) = delete;

private:
    std::ostream& os_;
    std::ios::fmtflags flags_;
    std::streamsize prec_;
};

} // namespace stuttometer
