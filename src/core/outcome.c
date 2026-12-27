#include "outcome.h"

#define CODE_BASE 10   /* away from what programs and shells use themselves */

int run_stopped(int outcome) {
    return outcome <= RUN_STOPPED_BY_BUDGET && outcome >= RUN_STOPPED_BY_SHUTDOWN;
}

const char *run_reason(int outcome) {
    switch (outcome) {
        case RUN_OK:                    return "";
        case RUN_STOPPED_BY_BUDGET:     return "budget";
        case RUN_STOPPED_BY_ITERATIONS: return "iterations";
        case RUN_STOPPED_BY_STEPS:      return "steps";
        case RUN_STOPPED_BY_TIME:       return "time";
        case RUN_STOPPED_BY_SHUTDOWN:   return "shutdown";
        case RUN_CUT:                   return "output_limit";
        default:                        return "error";
    }
}

int run_exit_code(int outcome) {
    if (outcome == RUN_OK) return 0;
    if (outcome <= RUN_STOPPED_BY_BUDGET && outcome >= RUN_CUT) return CODE_BASE - outcome;
    return 1;
}

int run_from_exit_code(int code) {
    if (code == 0) return RUN_OK;
    int outcome = CODE_BASE - code;
    return outcome <= RUN_STOPPED_BY_BUDGET && outcome >= RUN_CUT ? outcome : RUN_FAILED;
}
