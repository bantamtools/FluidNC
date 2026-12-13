// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The five unsigned pairing routes (client pairing design, sections 4 and 5;
// plan ruling 1): /api/v2/pair/start, key, finish, cancel and redeem. Thin
// WebServer glue over the pure Pairing::PairRoutes::handle. Device only.
#include "../Config.h"  // ENABLE_WIFI

#ifdef ENABLE_WIFI

class WebServer;

namespace WebUI {
    namespace ApiV2Pair {
        // Registers the five routes (HTTP_ANY; the route logic answers 400 to
        // any method but POST). Called from ApiV2::registerRoutes.
        void registerRoutes(WebServer* server);
    }
}

#endif
