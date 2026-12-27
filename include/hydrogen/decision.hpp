#pragma once

// The numeric decision manager. For a finding with a fix it shows the
// diagnostic and the diff and asks:
//
//   [0] accept            apply this change
//   [1] deny              leave the file as it is
//   [2] accept everytime  apply this and every later change of this run
//   [3] ask for changes   leave the file as it is, and record that changes
//                         were asked for
//
// An answer is a line holding one digit, 0 to 3, with optional spaces round
// it; anything else is asked again. The end of input answers deny for this
// and every later finding. When prompting is off (standard input is not a
// terminal, or --no-input), nothing is asked and nothing changes.

#include <istream>
#include <ostream>
#include <string>

namespace hydrogen {

enum class Decision {
    accepted,             // [0]
    accepted_everytime,   // [2], or after it
    denied,               // [1]
    changes_requested,    // [3]
    no_answer,            // the input ended
    not_asked,            // prompting is off
};

// How a decision is recorded in the receipt.
std::string decision_name(Decision d);

// Whether the change is applied.
bool applies(Decision d);

class DecisionManager {
public:
    DecisionManager(std::istream& in, std::ostream& out, bool prompting);

    // The decision on a fix whose diagnostic and diff are already shown. A
    // repair (a compiler's mend of code that does not compile) is always
    // asked about by itself: [2] is not offered, and an earlier [2] does not
    // answer for it.
    Decision ask(bool repair = false);

private:
    std::istream& in_;
    std::ostream& out_;
    bool prompting_;
    bool everytime_ = false;
    bool ended_ = false;
};

}  // namespace hydrogen
