#pragma once

#include <ios>
#include <locale>
#include <ostream>

namespace stuttometer {

/**
 * @brief RAII guard that saves and restores a std::ostream's formatting flags, precision, and locale.
 */
class StreamStateRestorer {
public:
    explicit StreamStateRestorer(std::ostream& os)
        : os_(os)
        , flags_(os.flags())
        , prec_(os.precision())
        , locale_(os.getloc()) {}

    ~StreamStateRestorer() {
        os_.imbue(locale_);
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
    std::locale locale_;
};

} // namespace stuttometer
