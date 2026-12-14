/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_net_StrawfoxUserAgent_h
#define mozilla_net_StrawfoxUserAgent_h

#include "nsIURI.h"
#include "nsString.h"

namespace mozilla::net {

inline constexpr auto kNfsu2UserAgent = nsLiteralCString(
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36");

inline bool UseNfsu2UserAgent(nsIURI* aURI) {
  if (!aURI || !(aURI->SchemeIs("https") || aURI->SchemeIs("http"))) {
    return false;
  }
  nsAutoCString host;
  return NS_SUCCEEDED(aURI->GetAsciiHost(host)) && host.EqualsLiteral("nfsu2.xyz");
}

}  // namespace mozilla::net

#endif
