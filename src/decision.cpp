#include "hydrogen/decision.hpp"

#include <string_view>

namespace hydrogen {

std::string decision_name(Decision d) {
    switch (d) {
        case Decision::accepted: return "accepted";
        case Decision::accepted_everytime: return "accepted-everytime";
        case Decision::denied: return "denied";
        case Decision::changes_requested: return "changes-requested";
        case Decision::no_answer: return "no-answer";
        case Decision::not_asked: return "not-asked";
    }
    return "not-asked";
}

bool applies(Decision d) { return d == Decision::accepted || d == Decision::accepted_everytime; }

DecisionManager::DecisionManager(std::istream& in, std::ostream& out, bool prompting)
    : in_(in), out_(out), prompting_(prompting) {}

Decision DecisionManager::ask(bool repair) {
    if (!prompting_) {
        return Decision::not_asked;
    }
    if (everytime_ && !repair) {
        out_ << "  accepted: [2] accept everytime was chosen earlier in this run\n";
        return Decision::accepted_everytime;
    }
    if (ended_) {
        return Decision::no_answer;
    }
    while (true) {
        out_ << (repair ? "  a repair: [2] accept everytime does not apply to it\n  [0] accept  [1] deny  [3] ask for changes\n  > "
                        : "  [0] accept  [1] deny  [2] accept everytime  [3] ask for changes\n  > ")
             << std::flush;
        std::string line;
        if (!std::getline(in_, line)) {
            out_ << "\n  the input ended: denied, and every later change too\n";
            ended_ = true;
            return Decision::no_answer;
        }
        std::string_view v = line;
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) {
            v.remove_prefix(1);
        }
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) {
            v.remove_suffix(1);
        }
        if (v == "0") {
            return Decision::accepted;
        }
        if (v == "1") {
            return Decision::denied;
        }
        if (v == "2" && repair) {
            out_ << "  [2] accept everytime is not offered for a repair: answer 0, 1 or 3\n";
            continue;
        }
        if (v == "2") {
            everytime_ = true;
            return Decision::accepted_everytime;
        }
        if (v == "3") {
            return Decision::changes_requested;
        }
        out_ << "  answer with one digit: 0, 1, 2 or 3\n";
    }
}

}  // namespace hydrogen
