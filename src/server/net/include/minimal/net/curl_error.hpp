#pragma once

#include <string>
#include <string_view>

#include "minimal/net/http_client.hpp"

namespace minimal::net {

// The HttpError a failed transfer's CURLcode maps to, for the codes the
// transfer's own state does not explain (a cap, a cancel or the idle timeout
// are decided before this, in http_client.cpp). Takes an int so this header
// stays curl-free like http_client.hpp. Not part of the plugin SDK: it exists
// so the mapping is testable without provoking every failure on the wire.
//
// `detail` is the transfer's CURLOPT_ERRORBUFFER: the cause ("SSL
// certificate problem: certificate has expired") where the code's generic
// text says only "SSL peer certificate or SSH remote key was not OK". Used,
// after SanitizeCurlErrorDetail, when anything is left of it; otherwise the
// message is curl_easy_strerror's.
HttpError HttpErrorForCurlCode(int curl_code, std::string_view detail = {});

// `detail` fit for a message: every credential-shaped span -- a URL's
// userinfo and query, a scheme-less "user:pass@" -- replaced by "***" (curl
// quotes a proxy string verbatim in some errors), ill-formed UTF-8 scrubbed,
// control characters as spaces, trimmed, and at most
// kMaxCurlErrorDetailBytes, cut on a UTF-8 boundary.
std::string SanitizeCurlErrorDetail(std::string_view detail);

}  // namespace minimal::net
