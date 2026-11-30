/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "HeadlessClipboard.h"

#include "nsCOMPtr.h"
#include "nsComponentManagerUtils.h"
#include "nsISupportsPrimitives.h"

#if defined(GECKO_W10M)
#  include "imgIContainer.h"
#  include "imgITools.h"
#  include "nsStreamUtils.h"
#  include "nsStringStream.h"

#  include <atomic>
#  include <cstdint>

namespace {

struct GeckoW10mClipboardBroker {
  int32_t (*writeText)(const uint16_t*, int32_t);
  int32_t (*readText)(uint16_t*, int32_t);
  void (*clear)();
  uint32_t (*sequence)();
};

std::atomic<const GeckoW10mClipboardBroker*> sGeckoW10mClipboardBroker{
    nullptr};

constexpr int32_t kMaxClipboardImageBytes = 64 * 1024 * 1024;
using WriteClipboardImage = int32_t (*)(const uint8_t*, int32_t,
                                       const uint16_t*, int32_t);
using ReadClipboardImage = int32_t (*)(uint8_t*, int32_t);
std::atomic<WriteClipboardImage> sWriteClipboardImage{nullptr};
std::atomic<ReadClipboardImage> sReadClipboardImage{nullptr};

nsresult EncodeClipboardImage(nsISupports* aData, nsIInputStream** aStream) {
  nsCOMPtr<imgIContainer> image = do_QueryInterface(aData);
  nsCOMPtr<imgITools> tools = do_GetService("@mozilla.org/image/tools;1");
  if (!image || !tools) {
    return NS_ERROR_NOT_AVAILABLE;
  }
  return tools->EncodeImage(image, nsLiteralCString(kPNGImageMime), u""_ns,
                            aStream);
}

bool GeckoW10mWriteClipboardText(const nsAString& aText) {
  const auto* broker = sGeckoW10mClipboardBroker.load();
  return broker && broker->writeText &&
         broker->writeText(
             reinterpret_cast<const uint16_t*>(aText.BeginReading()),
             static_cast<int32_t>(aText.Length())) == 1;
}

bool GeckoW10mReadClipboardText(nsAString& aText) {
  const auto* broker = sGeckoW10mClipboardBroker.load();
  if (!broker || !broker->readText) {
    return false;
  }
  const int32_t length = broker->readText(nullptr, 0);
  if (length < 0) {
    return false;
  }
  aText.SetLength(static_cast<uint32_t>(length));
  if (!length) {
    return true;
  }
  const int32_t copied = broker->readText(
      reinterpret_cast<uint16_t*>(aText.BeginWriting()), length);
  if (copied < 0) {
    aText.Truncate();
    return false;
  }
  aText.Truncate(static_cast<uint32_t>(copied));
  return true;
}

}  // namespace

extern "C" __declspec(dllexport) void gecko_w10m_set_clipboard_broker(
    const GeckoW10mClipboardBroker* aBroker) {
  sGeckoW10mClipboardBroker.store(aBroker);
}

extern "C" __declspec(dllexport) void gecko_w10m_set_clipboard_image_broker(
    WriteClipboardImage aWrite, ReadClipboardImage aRead) {
  sWriteClipboardImage.store(aWrite);
  sReadClipboardImage.store(aRead);
}
#endif

namespace mozilla::widget {

NS_IMPL_ISUPPORTS_INHERITED0(HeadlessClipboard, nsBaseClipboard)

HeadlessClipboard::HeadlessClipboard()
    : nsBaseClipboard(mozilla::dom::ClipboardCapabilities(
          true /* supportsSelectionClipboard */,
          true /* supportsFindClipboard */,
          true /* supportsSelectionCache */)) {
  for (auto& clipboard : mClipboards) {
    clipboard = MakeUnique<HeadlessClipboardData>();
  }
}

NS_IMETHODIMP
HeadlessClipboard::SetNativeClipboardData(nsITransferable* aTransferable,
                                          ClipboardType aWhichClipboard) {
  MOZ_DIAGNOSTIC_ASSERT(aTransferable);
  MOZ_DIAGNOSTIC_ASSERT(
      nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));

  nsTArray<nsCString> flavors;
  nsresult rv = aTransferable->FlavorsTransferableCanExport(flavors);
  if (NS_FAILED(rv)) {
    return rv;
  }

  auto& clipboard = mClipboards[aWhichClipboard];
  MOZ_ASSERT(clipboard);
  clipboard->Clear();

  for (const auto& flavor : flavors) {
    nsCOMPtr<nsISupports> data;
    rv = aTransferable->GetTransferData(flavor.get(), getter_AddRefs(data));
    if (NS_FAILED(rv)) {
      continue;
    }

    if (flavor.EqualsLiteral(kTextMime) || flavor.EqualsLiteral(kHTMLMime)) {
      nsCOMPtr<nsISupportsString> wideString = do_QueryInterface(data);
      if (!wideString) {
        continue;
      }
      nsAutoString utf16string;
      wideString->GetData(utf16string);
      if (flavor.EqualsLiteral(kTextMime)) {
        clipboard->SetText(utf16string);
      } else {
        clipboard->SetHTML(utf16string);
      }
    } else {
      clipboard->SetData(flavor, data);
    }
  }

#if defined(GECKO_W10M)
  if (aWhichClipboard == kGlobalClipboard) {
    if (auto writeImage = sWriteClipboardImage.load()) {
      nsCOMPtr<nsISupports> native =
          clipboard->GetData(nsLiteralCString(kNativeImageMime));
      if (native) {
        nsCOMPtr<nsIInputStream> stream;
        nsCString png;
        if (NS_SUCCEEDED(EncodeClipboardImage(native, getter_AddRefs(stream))) &&
            NS_SUCCEEDED(NS_ConsumeStream(stream, kMaxClipboardImageBytes + 1,
                                          png)) &&
            !png.IsEmpty() && png.Length() <= kMaxClipboardImageBytes &&
            writeImage(reinterpret_cast<const uint8_t*>(png.BeginReading()),
                       static_cast<int32_t>(png.Length()),
                       clipboard->HasText() ?
                           reinterpret_cast<const uint16_t*>(
                               clipboard->GetText().BeginReading()) : nullptr,
                       static_cast<int32_t>(clipboard->GetText().Length())) == 1) {
          return NS_OK;
        }
      }
    }
    const auto* broker = sGeckoW10mClipboardBroker.load();
    if (broker && broker->clear) {
      broker->clear();
    }
    if (clipboard->HasText()) {
      GeckoW10mWriteClipboardText(clipboard->GetText());
    }
  }
#endif

  return NS_OK;
}

mozilla::Result<nsCOMPtr<nsISupports>, nsresult>
HeadlessClipboard::GetNativeClipboardData(const nsACString& aFlavor,
                                          ClipboardType aWhichClipboard,
                                          uint64_t aThreshold) {
  MOZ_DIAGNOSTIC_ASSERT(
      nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));

  auto& clipboard = mClipboards[aWhichClipboard];
  MOZ_ASSERT(clipboard);

#if defined(GECKO_W10M)
  if (aFlavor.EqualsLiteral(kPNGImageMime)) {
    if (aWhichClipboard == kGlobalClipboard) {
      if (auto readImage = sReadClipboardImage.load()) {
        const int32_t size = readImage(nullptr, 0);
        if (size > 0 && size <= kMaxClipboardImageBytes) {
          if (aThreshold && static_cast<uint64_t>(size) > aThreshold) {
            return mozilla::Err(NS_ERROR_CLIPBOARD_TOO_BIG);
          }
          nsCString png;
          if (!png.SetLength(size, mozilla::fallible)) {
            return mozilla::Err(NS_ERROR_OUT_OF_MEMORY);
          }
          if (readImage(reinterpret_cast<uint8_t*>(png.BeginWriting()), size) ==
              size) {
            nsCOMPtr<nsIInputStream> stream;
            nsresult rv = NS_NewCStringInputStream(getter_AddRefs(stream),
                                                    std::move(png));
            if (NS_FAILED(rv)) {
              return mozilla::Err(rv);
            }
            return nsCOMPtr<nsISupports>(std::move(stream));
          }
        }
        return nsCOMPtr<nsISupports>{};
      }
    }
    nsCOMPtr<nsISupports> native =
        clipboard->GetData(nsLiteralCString(kNativeImageMime));
    nsCOMPtr<nsIInputStream> stream;
    if (native &&
        NS_SUCCEEDED(EncodeClipboardImage(native, getter_AddRefs(stream)))) {
      return nsCOMPtr<nsISupports>(std::move(stream));
    }
  }
  if (aWhichClipboard == kGlobalClipboard &&
      aFlavor.EqualsLiteral(kTextMime)) {
    nsAutoString systemText;
    if (GeckoW10mReadClipboardText(systemText)) {
      clipboard->SetText(systemText);
    }
  }
#endif

  if (!aFlavor.EqualsLiteral(kTextMime) && !aFlavor.EqualsLiteral(kHTMLMime)) {
    nsCOMPtr<nsISupports> data = clipboard->GetData(aFlavor);
    return data;
  }

  bool isText = aFlavor.EqualsLiteral(kTextMime);
  if (!(isText ? clipboard->HasText() : clipboard->HasHTML())) {
    return nsCOMPtr<nsISupports>{};
  }

  if (aThreshold && isText && clipboard->GetText().Length() > aThreshold) {
    return mozilla::Err(NS_ERROR_CLIPBOARD_TOO_BIG);
  }

  nsresult rv;
  nsCOMPtr<nsISupportsString> dataWrapper =
      do_CreateInstance(NS_SUPPORTS_STRING_CONTRACTID, &rv);
  rv = dataWrapper->SetData(isText ? clipboard->GetText()
                                   : clipboard->GetHTML());
  if (NS_WARN_IF(NS_FAILED(rv))) {
    return nsCOMPtr<nsISupports>{};
  }

  return nsCOMPtr<nsISupports>(std::move(dataWrapper));
}

nsresult HeadlessClipboard::EmptyNativeClipboardData(
    ClipboardType aWhichClipboard) {
  MOZ_DIAGNOSTIC_ASSERT(
      nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));
  auto& clipboard = mClipboards[aWhichClipboard];
  MOZ_ASSERT(clipboard);
  clipboard->Clear();
#if defined(GECKO_W10M)
  const auto* broker = sGeckoW10mClipboardBroker.load();
  if (aWhichClipboard == kGlobalClipboard && broker && broker->clear) {
    broker->clear();
  }
#endif
  return NS_OK;
}

mozilla::Result<int32_t, nsresult>
HeadlessClipboard::GetNativeClipboardSequenceNumber(
    ClipboardType aWhichClipboard) {
  MOZ_DIAGNOSTIC_ASSERT(
      nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));
  auto& clipboard = mClipboards[aWhichClipboard];
  MOZ_ASSERT(clipboard);
#if defined(GECKO_W10M)
  const auto* broker = sGeckoW10mClipboardBroker.load();
  if (aWhichClipboard == kGlobalClipboard && broker && broker->sequence) {
    return static_cast<int32_t>(broker->sequence());
  }
#endif
  return clipboard->GetChangeCount();
  ;
}

mozilla::Result<bool, nsresult>
HeadlessClipboard::HasNativeClipboardDataMatchingFlavors(
    const nsTArray<nsCString>& aFlavorList, ClipboardType aWhichClipboard) {
  MOZ_DIAGNOSTIC_ASSERT(
      nsIClipboard::IsClipboardTypeSupported(aWhichClipboard));

  auto& clipboard = mClipboards[aWhichClipboard];
  MOZ_ASSERT(clipboard);

#if defined(GECKO_W10M)
  if (aWhichClipboard == kGlobalClipboard) {
    for (const auto& flavor : aFlavorList) {
      if (flavor.EqualsLiteral(kTextMime)) {
        nsAutoString systemText;
        if (GeckoW10mReadClipboardText(systemText)) {
          clipboard->SetText(systemText);
        }
        break;
      }
    }
  }
#endif

  // Retrieve the union of all aHasType in aFlavorList
  for (auto& flavor : aFlavorList) {
#if defined(GECKO_W10M)
    if (flavor.EqualsLiteral(kPNGImageMime)) {
      auto readImage = sReadClipboardImage.load();
      if ((aWhichClipboard == kGlobalClipboard && readImage &&
           readImage(nullptr, 0) > 0) ||
          ((aWhichClipboard != kGlobalClipboard || !readImage) &&
           clipboard->HasData(nsLiteralCString(kNativeImageMime)))) {
        return true;
      }
    }
#endif
    if ((flavor.EqualsLiteral(kTextMime) && clipboard->HasText()) ||
        (flavor.EqualsLiteral(kHTMLMime) && clipboard->HasHTML())) {
      return true;
    }
    if (clipboard->HasData(flavor)) {
      return true;
    }
  }
  return false;
}

}  // namespace mozilla::widget
