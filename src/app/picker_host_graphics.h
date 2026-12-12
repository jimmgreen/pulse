#pragma once

#include "../ui/ui_compositor.h"
#include <future>
#include <wrl/client.h>

namespace pulse::app {

// Only the standalone picker host owns this work. Keep the shared DirectWrite
// factory alive across first paint, without touching the UI typography cache.
class PickerHostGraphics {
public:
    PickerHostGraphics() noexcept {
        try {
            ui::Compositor::PrefetchSharedDevice();
            fonts_ = std::async(std::launch::async, [] {
                Microsoft::WRL::ComPtr<IDWriteFactory2> factory;
                if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2),
                        reinterpret_cast<IUnknown**>(factory.GetAddressOf())))) {
                    Microsoft::WRL::ComPtr<IDWriteFontCollection> collection;
                    factory->GetSystemFontCollection(&collection, FALSE);
                    Microsoft::WRL::ComPtr<IDWriteFontFallback> fallback;
                    factory->GetSystemFontFallback(&fallback);
                }
                return factory;
            });
        } catch (...) {
            // Optional warm-up. Normal compositor initialization still runs.
        }
    }

private:
    std::future<Microsoft::WRL::ComPtr<IDWriteFactory2>> fonts_;
};

} // namespace pulse::app
