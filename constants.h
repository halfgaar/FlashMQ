#ifndef CONSTANTS_H
#define CONSTANTS_H

#include <chrono>

static constexpr std::chrono::seconds KEEPALIVE_CHECK_INTERVAL(1);
static constexpr std::chrono::seconds AUTHENTICATION_TIMEOUT(20);
static constexpr std::chrono::seconds UNAUTHENTICATED_RECHECK_INTERVAL(5);
static_assert(KEEPALIVE_CHECK_INTERVAL < AUTHENTICATION_TIMEOUT / 2);


#endif // CONSTANTS_H
