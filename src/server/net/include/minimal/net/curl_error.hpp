#pragma once

#include "minimal/net/http_client.hpp"

namespace minimal::net {

// The HttpError a failed transfer's CURLcode maps to, for the codes the
// transfer's own state does not explain (a cap, a cancel or the idle timeout
// are decided before this, in http_client.cpp). Takes an int so this header
// stays curl-free like http_client.hpp. Not part of the plugin SDK: it exists
// so the mapping is testable without provoking every failure on the wire.
HttpError HttpErrorForCurlCode(int curl_code);

}  // namespace minimal::net
