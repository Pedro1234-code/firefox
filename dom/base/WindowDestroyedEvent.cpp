/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "WindowDestroyedEvent.h"

#include "js/Wrapper.h"
#include "jsapi.h"
#include "mozilla/AppShutdown.h"
#include "mozilla/BasePrincipal.h"
#include "mozilla/Components.h"
#include "mozilla/ProfilerLabels.h"
#include "nsCOMPtr.h"
#include "nsContentUtils.h"
#include "nsFocusManager.h"
#include "nsGlobalWindowInner.h"
#include "nsGlobalWindowOuter.h"
#include "nsIAppStartup.h"
#include "nsIPrincipal.h"
#include "nsISupportsPrimitives.h"
#include "nsJSPrincipals.h"
#include "nsJSUtils.h"
#include "xpcpublic.h"

#if defined(GECKO_W10M)
#  include "mozilla/ClearOnShutdown.h"
#  include "mozilla/StaticPtr.h"
#  include "mozilla/Sprintf.h"
#  include "nsJSEnvironment.h"
#  include "nsTHashMap.h"
#endif

namespace mozilla {

#if defined(GECKO_W10M)
extern "C" void GeckoW10mNote(const char*);
extern "C" void GeckoW10mGetWasmMemoryLedger(uint64_t*, uint64_t*, uint64_t*,
                                             uint64_t*, uint64_t*);

namespace {
// Main thread only. Never keep a window or its JS global alive for cleanup.
struct WasmWindowState {
  bool workersPending = false;
  bool wrappersCleared = false;
  bool queued = false;
  uint32_t pendingReleases = 0;
};
using WasmWindows = nsTHashMap<nsUint64HashKey, WasmWindowState>;
StaticAutoPtr<WasmWindows> sWasmWindows;

uint64_t LiveWasmBytes() {
  uint64_t reserved, committed, live, allocated, freed;
  GeckoW10mGetWasmMemoryLedger(&reserved, &committed, &live, &allocated, &freed);
  return committed;
}

void MaybeCollectWasmWindow(uint64_t aId) {
  auto entry = sWasmWindows->Lookup(aId);
  if (!entry || entry.Data().queued || entry.Data().workersPending ||
      entry.Data().pendingReleases || !entry.Data().wrappersCleared) {
    return;
  }
  entry.Data().queued = true;
  // UnregisterWorker and the wrapper cleanup runnable may still have local
  // references. Collect on the next turn, after those stacks have unwound.
  NS_DispatchToCurrentThread(NS_NewRunnableFunction(
      "CollectDetachedWasmWindow", [aId] {
        if (!sWasmWindows ||
            AppShutdown::IsInOrBeyond(ShutdownPhase::AppShutdownConfirmed)) {
          return;
        }
        // Unregistration precedes ProxyReleaseMainThreadObjects. The last
        // worker may have queued its release after this runnable.
        {
          auto state = sWasmWindows->Lookup(aId);
          if (!state) {
            return;
          }
          if (state.Data().pendingReleases || state.Data().workersPending) {
            state.Data().queued = false;
            return;
          }
          state.Remove();
        }
        const uint64_t before = LiveWasmBytes();
        if (before < 512ULL * 1024 * 1024) {
          return;
        }
        nsJSContext::DoLowMemoryGC();
        char line[160];
        SprintfLiteral(line, "wasm-memory: window-teardown id=%llu before=%llu after=%llu",
                       static_cast<unsigned long long>(aId),
                       static_cast<unsigned long long>(before),
                       static_cast<unsigned long long>(LiveWasmBytes()));
        GeckoW10mNote(line);
      }));
}
}  // namespace

extern "C" void GeckoW10mTrackWasmWindow(JSContext* aCx) {
  if (!NS_IsMainThread() ||
      AppShutdown::IsInOrBeyond(ShutdownPhase::AppShutdownConfirmed)) {
    return;
  }
  auto* window = xpc::CurrentWindowOrNull(aCx);
  if (!window || window->IsDying()) {
    return;
  }
  if (!sWasmWindows) {
    sWasmWindows = new WasmWindows();
    ClearOnShutdown(&sWasmWindows);
  }
  sWasmWindows->LookupOrInsert(window->WindowID());
}

bool WindowDestroyedEvent::BeginWorkerWindowRelease(uint64_t aId) {
  MOZ_ASSERT(NS_IsMainThread());
  if (sWasmWindows) {
    if (auto entry = sWasmWindows->Lookup(aId)) {
      ++entry.Data().pendingReleases;
      return true;
    }
  }
  return false;
}

void WindowDestroyedEvent::EndWorkerWindowRelease(uint64_t aId) {
  MOZ_ASSERT(NS_IsMainThread());
  if (!sWasmWindows) {
    return;
  }
  if (auto entry = sWasmWindows->Lookup(aId)) {
    MOZ_ASSERT(entry.Data().pendingReleases);
    --entry.Data().pendingReleases;
  }
  MaybeCollectWasmWindow(aId);
}

void WindowDestroyedEvent::SetWasmWorkersPending(uint64_t aId, bool aPending) {
  MOZ_ASSERT(NS_IsMainThread());
  if (!sWasmWindows) {
    return;
  }
  if (auto entry = sWasmWindows->Lookup(aId)) {
    entry.Data().workersPending = aPending;
  }
  if (!aPending) {
    MaybeCollectWasmWindow(aId);
  }
}
#endif

struct BrowserCompartmentMatcher : public js::CompartmentFilter {
  bool match(JS::Compartment* aC) const override {
    return !xpc::MightBeWebContentCompartment(aC);
  }
};

WindowDestroyedEvent::WindowDestroyedEvent(nsGlobalWindowInner* aWindow,
                                           uint64_t aID, const char* aTopic)
    : mozilla::Runnable("WindowDestroyedEvent"),
      mID(aID),
      mPhase(Phase::Destroying),
      mTopic(aTopic),
      mIsInnerWindow(true) {
  mWindow = do_GetWeakReference(aWindow);
}

WindowDestroyedEvent::WindowDestroyedEvent(nsGlobalWindowOuter* aWindow,
                                           uint64_t aID, const char* aTopic)
    : mozilla::Runnable("WindowDestroyedEvent"),
      mID(aID),
      mPhase(Phase::Destroying),
      mTopic(aTopic),
      mIsInnerWindow(false) {
  mWindow = do_GetWeakReference(aWindow);
}

NS_IMETHODIMP
WindowDestroyedEvent::Run() {
  AUTO_PROFILER_LABEL("WindowDestroyedEvent::Run", OTHER);

  nsCOMPtr<nsPIDOMWindowOuter> nukedOuter;

  nsCOMPtr<nsIObserverService> observerService = services::GetObserverService();
  if (!observerService) {
    return NS_OK;
  }

  nsCOMPtr<nsISupportsPRUint64> wrapper =
      do_CreateInstance(NS_SUPPORTS_PRUINT64_CONTRACTID);
  if (wrapper) {
    wrapper->SetData(mID);
    observerService->NotifyObservers(wrapper, mTopic.get(), nullptr);
  }

  switch (mPhase) {
    case Phase::Destroying: {
      bool skipNukeCrossCompartment = false;
#ifndef DEBUG
      skipNukeCrossCompartment =
          AppShutdown::IsInOrBeyond(ShutdownPhase::AppShutdownConfirmed);
#endif

      if (!skipNukeCrossCompartment) {
        // The compartment nuking phase might be too expensive, so do that
        // part off of idle dispatch.

        // For the compartment nuking phase, we dispatch either an
        // inner-window-nuked or an outer-window-nuked notification.
        // This will allow tests to wait for compartment nuking to happen.
        if (mTopic.EqualsLiteral("inner-window-destroyed")) {
          mTopic.AssignLiteral("inner-window-nuked");
        } else if (mTopic.EqualsLiteral("outer-window-destroyed")) {
          mTopic.AssignLiteral("outer-window-nuked");
        }
        mPhase = Phase::Nuking;

        nsCOMPtr<nsIRunnable> copy(this);
#if defined(GECKO_W10M)
        // A replacement document can run its loader before the idle queue.
        if (mIsInnerWindow && sWasmWindows && sWasmWindows->Contains(mID)) {
          return NS_DispatchToCurrentThread(copy.forget());
        }
#endif
        NS_DispatchToCurrentThreadQueue(copy.forget(), 1000,
                                        EventQueuePriority::Idle);
      }
    } break;

    case Phase::Nuking: {
      nsCOMPtr<nsISupports> window = do_QueryReferent(mWindow);
      if (window) {
        nsGlobalWindowInner* currentInner;
        if (mIsInnerWindow) {
          currentInner = nsGlobalWindowInner::FromSupports(window);
        } else {
          nsGlobalWindowOuter* outer =
              nsGlobalWindowOuter::FromSupports(window);
          currentInner =
              nsGlobalWindowInner::Cast(outer->GetCurrentInnerWindow());
          nukedOuter = outer;
        }
        NS_ENSURE_TRUE(currentInner, NS_OK);

        dom::AutoJSAPI jsapi;
        jsapi.Init();
        JSContext* cx = jsapi.cx();
        JS::Rooted<JSObject*> obj(cx, currentInner->GetGlobalJSObject());
        if (obj && !js::IsSystemRealm(js::GetNonCCWObjectRealm(obj))) {
          JS::Realm* realm = js::GetNonCCWObjectRealm(obj);

          xpc::NukeJSStackFrames(realm);

          nsCOMPtr<nsIPrincipal> pc =
              nsJSPrincipals::get(JS::GetRealmPrincipals(realm));

          if (BasePrincipal::Cast(pc)->AddonPolicy()) {
            // We want to nuke all references to the add-on realm.
            xpc::NukeAllWrappersForRealm(cx, realm,
                                         mIsInnerWindow
                                             ? js::DontNukeWindowReferences
                                             : js::NukeWindowReferences);
          } else {
            // We only want to nuke wrappers for the chrome->content case
            js::NukeCrossCompartmentWrappers(
                cx, BrowserCompartmentMatcher(), realm,
                mIsInnerWindow ? js::DontNukeWindowReferences
                               : js::NukeWindowReferences,
                js::NukeIncomingReferences);
          }
        }
      }
#if defined(GECKO_W10M)
      if (mIsInnerWindow && sWasmWindows) {
        if (auto entry = sWasmWindows->Lookup(mID)) {
          entry.Data().wrappersCleared = true;
        }
        MaybeCollectWasmWindow(mID);
      }
#endif
    } break;
  }

  if (nukedOuter) {
    nsFocusManager* fm = nsFocusManager::GetFocusManager();
    if (fm) {
      fm->WasNuked(nukedOuter);
    }
  }

  return NS_OK;
}

}  // namespace mozilla
