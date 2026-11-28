#include "agent/write_admission.h"

namespace runtime_agent {

const char* describe(const WriteAdmissionBasis basis) noexcept
{
    switch (basis) {
    case WriteAdmissionBasis::AlreadyQuiescent:
        return "already-quiescent";
    case WriteAdmissionBasis::RequestBoundary:
        return "request-boundary";
    case WriteAdmissionBasis::Drained:
        return "drained";
    }
    return "unknown";
}

bool attributable(const LiveTextWriteAdmission& admission, std::string& error)
{
    if (admission.provider().empty()) {
        error = "an admission has to identify its provider";
        return false;
    }
    if (admission.detail().empty()) {
        error = "an admission has to contain the detail of its basis";
        return false;
    }
    if (admission.target().empty()) {
        error = "an admission has to identify the written target";
        return false;
    }
    if (admission.basis() == WriteAdmissionBasis::RequestBoundary
        && admission.buildId().empty()) {
        error = "a request-boundary admission is a claim made by one build about one function, "
                "so it has to identify the build";
        return false;
    }
    return true;
}

} // namespace runtime_agent
