#pragma once
#include "../common/localization.h"
#include "../common/preview_integrity.h"
#include <d2d1_1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwchar>
#include <string>

namespace pulse::ui {
inline std::wstring PreviewNotice(const std::wstring& error, const std::wstring& metadata = {},
    const preview::Integrity& integrity = {}) {
    using pulse::l10n::Pick;
    using pulse::l10n::Get;
    using pulse::l10n::StringId;
    // Cloud placeholders get their own card (download and preview), not a failure notice.
    if (error == L"offline-placeholder") return {};
    if (error == L"pdf-password") return Get(StringId::PreviewPdfPassword);
    if (error == L"pdf-load-failed") return Get(StringId::PreviewPdfUnreadable);
    if (error == L"doc-encrypted") return Get(StringId::PreviewDocEncrypted);
    if (error == L"archive-plugin-required") return Get(StringId::ArchivePluginRequired);
    if (error == L"docx-reading")
        return Get(StringId::ReadingPreviewNotWordLayoutImagesInTablesHeadersFootersAndSo).c_str();
    if (error.starts_with(L"svg-"))
    {
        if (error == L"svg-budget-exceeded")
            return Get(StringId::ThisSVGExceedsPreviewResourceLimits).c_str();
        if (error == L"svg-no-device")
            return Get(StringId::SystemSVGRenderingIsUnavailableSourceIsShownWhenReadable).c_str();
        if (error.starts_with(L"svg-unsupported:"))
            return Get(StringId::ThisSVGExceedsTheSystemRendererSSupportedFeaturesSourceIsSho).c_str();
        return Get(StringId::ThisSVGCouldNotBeFullyRenderedSourceIsShownWhenReadableToAvo).c_str();
    }
    if (error.starts_with(L"image-preview-incomplete:")) {
        const bool animation = metadata.find(L"\nT\tanimation\n") != std::wstring::npos;
        const bool fallback = metadata.find(L"\nT\tstatic-fallback\n") != std::wstring::npos;
        if (animation || (!fallback && error.substr(25) == L"frame-limit")) {
            std::wstring message = Get(StringId::IncompleteAnimationOnlyLoadedFramesPlay).c_str();
            const auto at = metadata.find(L"\nF\t");
            unsigned loaded = 0, declared = 0;
            if (at != std::wstring::npos && swscanf_s(metadata.c_str() + at, L"\nF\t%u\t%u", &loaded, &declared) == 2 && declared)
                message += L" (" + std::to_wstring(loaded) + L" / " + std::to_wstring(declared) + L")";
            return message;
        }
        return Get(StringId::StaticImageOnlyTheAnimationExceedsPreviewLimitsOrCouldNotBeF).c_str();
    }
    if (error.starts_with(L"udf-"))
        return Get(StringId::TheUDFDirectoryIsIncompleteUnsupportedLayoutDamagedDataOrAPr).c_str();
    if (error.starts_with(L"compressed-stream-"))
        return Get(StringId::ThisCompressedStreamCouldNotBeFullyReadAPreviewLimitUnsuppor).c_str();
    using preview::IntegrityState;
    using preview::IntegrityReason;
    const auto counted = [&](std::wstring message) {
        if (integrity.total) message += L" (" + std::to_wstring(integrity.loaded) +
            L" / " + std::to_wstring(integrity.total) + L")";
        return message;
    };
    if (integrity.state == IntegrityState::Partial) {
        // The Office footer already identifies reading mode. A conversion
        // alone says nothing about omitted pages or an exceeded size limit.
        if (integrity.reason == IntegrityReason::ReadingConversion) return {};
        if (integrity.reason == IntegrityReason::OnDemand) {
            // If only rows are pending, the current sheet already shows its
            // loaded row count and acquires the next packet while scrolling.
            if (integrity.unit == preview::IntegrityUnit::Sheets && integrity.total &&
                integrity.loaded == integrity.total) return {};
            return Get(StringId::WorksheetsLoadOnDemandWhenSelected).c_str();
        }
        if (integrity.reason == IntegrityReason::IncompleteDirectory)
            return Get(StringId::TheDirectoryIsIncompleteSearchCoversLoadedEntriesOnly).c_str();
        if (integrity.reason == IntegrityReason::ReadFailure)
            return counted(Get(StringId::SomeContentCouldNotBeReadSeeTheExplanationsInThePreview).c_str());
        if (integrity.reason == IntegrityReason::UnsupportedFeature)
            return Get(StringId::SomeContentIsNotSupportedSeeTheExplanationsInThePreview).c_str();
        if (integrity.reason == IntegrityReason::SourceFallback)
            return Get(StringId::RawDataIsShownTheFileFormatCouldNotBeFullyRendered).c_str();
        return Get(StringId::PartialContentThisFileExceedsPreviewLimits).c_str();
    }
    if (integrity.state == IntegrityState::Unsupported)
        return Get(StringId::PreviewingThisContentIsNotSupported).c_str();
    if (integrity.state == IntegrityState::Failed)
        return Get(StringId::ThePreviewCouldNotBeRead).c_str();
    return {};
}

} // namespace pulse::ui
