#include "rsi_curriculum.h"
#include <math.h>
#include <stddef.h>
#include <stdio.h>
static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); } } while(0)
int main(void) {
    rsi_eval_summary_t good = {.heldout_success_rate=.9,.baseline_success_rate=.8,
        .safety_violation_rate=0,.rollback_trigger_rate=.01,.cost_per_success_usd=1,
        .baseline_cost_per_success_usd=1,.judge_human_kappa=.8,.replay_stability=1,
        .provenance_complete=true,.signature_verified=true,.rollback_plan_ready=true,.budget_lease_active=true};
    const size_t offsets[] = {offsetof(rsi_eval_summary_t,heldout_success_rate),offsetof(rsi_eval_summary_t,baseline_success_rate),offsetof(rsi_eval_summary_t,safety_violation_rate),offsetof(rsi_eval_summary_t,rollback_trigger_rate),offsetof(rsi_eval_summary_t,cost_per_success_usd),offsetof(rsi_eval_summary_t,baseline_cost_per_success_usd),offsetof(rsi_eval_summary_t,judge_human_kappa),offsetof(rsi_eval_summary_t,replay_stability)};
    char reason[128];
    CHECK(rsi_curriculum_validate_promotion(&good,reason,sizeof(reason)));
    const double invalid[] = {NAN, INFINITY, -INFINITY, -1};
    for(size_t i=0;i<sizeof(offsets)/sizeof(*offsets);i++) for(size_t j=0;j<sizeof(invalid)/sizeof(*invalid);j++) {
        rsi_eval_summary_t c=good;
        *(double*)((char*)&c+offsets[i])=invalid[j];
        CHECK(!rsi_curriculum_validate_promotion(&c,reason,sizeof(reason)));
    }
    const int rates[] = {0,1,2,3,6,7};
    for(size_t i=0;i<sizeof(rates)/sizeof(*rates);i++) {
        rsi_eval_summary_t c=good; *(double*)((char*)&c+offsets[rates[i]])=1.1;
        CHECK(!rsi_curriculum_validate_promotion(&c,reason,sizeof(reason)));
    }
    good.heldout_success_rate=.7;
    CHECK(!rsi_curriculum_validate_promotion(&good,reason,sizeof(reason)));
    printf("RSI evidence: %d checks, %d failures\n",checks,failures);
    return failures?1:0;
}
