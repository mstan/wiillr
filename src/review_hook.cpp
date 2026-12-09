/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/review_hook.h"
extern "C" {
#include "debug/cost_ring.h"
}
#if GCN_COST_RING_ENABLED
namespace {
WiiReviewHookClassifier installed_classifier;
struct RendererScope {
    u64 token=gcn_cost_renderer_scope_begin();
    bool normal_return=false;
    ~RendererScope(){gcn_cost_renderer_scope_end(token,normal_return);}
};
}
#endif
extern "C" void wii_review_hook_classifier(WiiReviewHookClassifier classifier) {
#if GCN_COST_RING_ENABLED
    installed_classifier=classifier;
#else
    (void)classifier;
#endif
}
extern "C" bool wii_review_hook_classifier_registered(void) {
#if GCN_COST_RING_ENABLED
    return installed_classifier!=nullptr;
#else
    return false;
#endif
}
extern "C" int wii_review_hook_call(CPUState* cpu,uint32_t address,WiiReviewHookBody body) {
    if(!body)return 0;
#if GCN_COST_RING_ENABLED
    if(installed_classifier && installed_classifier(cpu,address,body)) {
        /* DataFault and other C++ exceptions leave normal_return false while
         * unwinding. A nonlocal escape that bypasses destructors leaves an
         * open core scope, invalidating the affected field's exclusion. */
        RendererScope scope;
        const int result=body(cpu,address);
        scope.normal_return=true;
        return result;
    }
#endif
    return body(cpu,address);
}
