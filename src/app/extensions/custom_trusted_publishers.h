#pragma once

#include <array>
#include <string_view>

namespace pulse::extensions {

struct BuiltInTrustedPublisher {
    std::string_view id;
    std::string_view name;
    std::string_view public_key;
};

// Built-in custom publisher keys trusted by this Pulse build without requiring
// Developer Mode. Only public keys (CNG RSAPUBLICBLOB hex) and their SHA-256
// pins are stored here; private keys remain strictly offline.
inline constexpr std::array<BuiltInTrustedPublisher, 1> kBuiltInTrustedPublishers{{
    {
        "2c24b6bd761f2ef40c6a4e19d517b5a8b764d7f1775fbb858f7d8c9b9d7e2aa0",
        "Pulse Custom Publisher",
        "525341310008000003000000000100000000000000000000010001d1e4526827"
        "2cf3912bad34b7316b28e4c8360e154b24faf42d9022105943c8a076535f008f"
        "f097192d2586b9124b8d3163a05752f7ea8cb08fd655ed854759d52f02eef29d"
        "ebac9114d36f5edbe67daf335ad846c3f42166bd600bef3753e003d68299e614"
        "16a62db51ae5fe1eb144dc963ab95d2b5390c4362ba00611d0ed96d0cc9d8f04"
        "6d86faa0b3a9d82858a714d4697b1d60ba29f99e6cabe97b3bfc98b5136fa37d"
        "f2e0f72f5ff4425f7cf149645338f2a00537cd38df035bbb13f36fefc9b78bf8"
        "6e504382b8f2ffa937669d481b058fcdbaf9fca60f0f7aaa2a581f7c973c28b7"
        "44b3dd46f502a58984ecf7e5de70803a61276d3cd48b982647c35d",
    },
}};

inline std::string_view LookupBuiltInTrustedPublisherKey(std::string_view publisher_id) noexcept {
    for (const auto& entry : kBuiltInTrustedPublishers) {
        if (entry.id == publisher_id) return entry.public_key;
    }
    return {};
}

} // namespace pulse::extensions
