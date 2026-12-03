#include "diagnostics_adapter.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <utility>

namespace pulse::extensions::native {
namespace {

PulseStringView View(const std::string& text) noexcept {
    return {text.empty() ? "" : text.data(), static_cast<uint32_t>(text.size())};
}

std::wstring SanitizeAsciiIdWide(std::string_view value) {
    if (value.empty()) return L"unknown";
    std::wstring out;
    out.reserve(value.size());
    for (const unsigned char ch : value) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-' ||
            ch == ':' || ch == '/') {
            out.push_back(static_cast<wchar_t>(ch));
        } else {
            out.push_back(L'_');
        }
    }
    return out;
}

bool ValidCategory(PulseStringView view, std::string& out, std::wstring& wide_out) {
    out.clear();
    wide_out.clear();
    if (!view.data || view.length == 0 || view.length > DiagnosticsAdapter::kMaxLogCategoryBytes)
        return false;
    out.reserve(view.length);
    wide_out.reserve(view.length);
    for (uint32_t i = 0; i < view.length; ++i) {
        const unsigned char ch = static_cast<unsigned char>(view.data[i]);
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-' ||
                        ch == ':' || ch == '/';
        if (!ok) return false;
        out.push_back(static_cast<char>(ch));
        wide_out.push_back(static_cast<wchar_t>(ch));
    }
    return true;
}

bool ValidMessage(PulseStringView view, std::string& out, std::wstring& wide_out) {
    out.clear();
    wide_out.clear();
    if (!view.data || view.length == 0 || view.length > DiagnosticsAdapter::kMaxLogMessageBytes)
        return false;
    for (uint32_t i = 0; i < view.length; ++i) {
        const unsigned char ch = static_cast<unsigned char>(view.data[i]);
        if (ch == 0 || ch == 0x7Fu) return false;
        if (ch < 0x20u && ch != '\t' && ch != '\n' && ch != '\r') return false;
    }
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, view.data,
                                      static_cast<int>(view.length), nullptr, 0);
    if (n <= 0) return false;
    wide_out.resize(static_cast<size_t>(n));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, view.data,
                            static_cast<int>(view.length), wide_out.data(), n) != n) {
        wide_out.clear();
        return false;
    }
    out.assign(view.data, view.length);
    return true;
}

} // namespace

struct DiagnosticsAdapter::State : std::enable_shared_from_this<State> {
    DWORD thread = GetCurrentThreadId();
    std::shared_ptr<DiagnosticsSink> sink;
    std::function<bool()> alive;
    std::atomic<bool> closed{false};
    int callbacks = 0;

    std::mutex log_mutex;
    std::string package_id;
    std::wstring wide_package_id;
    DiagnosticsLogWriter log_writer;
    bool rate_initialized = false;
    std::chrono::steady_clock::time_point last_refill{};
    double tokens = DiagnosticsAdapter::kLogBurstCapacity;

    State(std::shared_ptr<DiagnosticsSink> s, std::function<bool()> live,
          std::string pkg, DiagnosticsLogWriter writer)
        : sink(s ? std::move(s) : std::make_shared<DiagnosticsSink>()),
          alive(std::move(live)),
          package_id(std::move(pkg)),
          wide_package_id(SanitizeAsciiIdWide(package_id)),
          log_writer(std::move(writer)) {}

    bool Valid() const noexcept {
        return GetCurrentThreadId() == thread && !closed.load(std::memory_order_acquire) &&
               (!alive || alive());
    }

    static PulseStatus PULSE_CALL GetLastError(void* context, PulseDiagnosticFn callback, void* user) noexcept {
        if (!context || !callback) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (!self->Valid()) return PULSE_ERROR_STATE;
            const auto snap = self->sink->Read();
            PulseDiagnosticInfo info{};
            info.size = sizeof(info);
            info.status = snap.status;
            info.sequence = snap.sequence;
            info.interface_name = View(snap.interface_name);
            info.operation = View(snap.operation);
            info.subject = View(snap.subject);
            info.field = View(snap.field);
            info.message = View(snap.message);
            ++self->callbacks;
            try { callback(user, &info); } catch (...) {}
            --self->callbacks;
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL ClearLastError(void* context) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (!self->Valid()) return PULSE_ERROR_STATE;
            self->sink->Clear();
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL Log(void* context, uint32_t level,
                                      PulseStringView category, PulseStringView message) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            auto self = static_cast<State*>(context)->shared_from_this();
            if (self->closed.load(std::memory_order_acquire)) return PULSE_ERROR_STATE;
            if (GetCurrentThreadId() == self->thread && self->alive && !self->alive())
                return PULSE_ERROR_STATE;
            if (level > PULSE_LOG_ERROR) return PULSE_ERROR_ARGUMENT;
            std::string cat_utf8, msg_utf8;
            std::wstring cat_wide, msg_wide;
            if (!ValidCategory(category, cat_utf8, cat_wide)) return PULSE_ERROR_ARGUMENT;
            if (!ValidMessage(message, msg_utf8, msg_wide)) return PULSE_ERROR_ARGUMENT;

            DiagnosticsLogWriter writer;
            std::string pkg_utf8;
            std::wstring pkg_wide;
            {
                std::lock_guard lock(self->log_mutex);
                if (self->closed.load(std::memory_order_acquire)) return PULSE_ERROR_STATE;
                const auto now = std::chrono::steady_clock::now();
                if (!self->rate_initialized) {
                    self->rate_initialized = true;
                    self->last_refill = now;
                    self->tokens = DiagnosticsAdapter::kLogBurstCapacity;
                } else if (now > self->last_refill) {
                    const double elapsed = std::chrono::duration<double>(now - self->last_refill).count();
                    self->tokens = (std::min)(DiagnosticsAdapter::kLogBurstCapacity,
                                              self->tokens + elapsed * DiagnosticsAdapter::kLogRatePerSecond);
                    self->last_refill = now;
                }
                if (self->tokens < 1.0) return PULSE_ERROR_STATE;
                self->tokens -= 1.0;
                writer = self->log_writer;
                pkg_utf8 = self->package_id;
                pkg_wide = self->wide_package_id;
            }
            if (writer) {
                const DiagnosticsLogRecord record{
                    level,
                    pkg_utf8,
                    cat_utf8,
                    msg_utf8,
                    pkg_wide,
                    cat_wide,
                    msg_wide,
                };
                try { writer(record); } catch (...) {}
            }
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }
};

DiagnosticsAdapter::DiagnosticsAdapter(std::shared_ptr<DiagnosticsSink> sink,
                                       std::function<bool()> alive,
                                       std::string package_id,
                                       DiagnosticsLogWriter log_writer)
    : sink_(sink ? std::move(sink) : std::make_shared<DiagnosticsSink>()),
      state_(std::make_shared<State>(sink_, std::move(alive), std::move(package_id), std::move(log_writer))) {}

DiagnosticsAdapter::~DiagnosticsAdapter() { Close(); }

void DiagnosticsAdapter::SetLogWriter(DiagnosticsLogWriter writer) {
    if (!state_) return;
    std::lock_guard lock(state_->log_mutex);
    if (!state_->closed.load(std::memory_order_acquire)) {
        state_->log_writer = std::move(writer);
    }
}

void DiagnosticsAdapter::SetPackageId(std::string package_id) {
    if (!state_) return;
    std::lock_guard lock(state_->log_mutex);
    state_->package_id = std::move(package_id);
    state_->wide_package_id = SanitizeAsciiIdWide(state_->package_id);
}

PulseStatus DiagnosticsAdapter::Query(uint32_t version, void* out, uint32_t size) const noexcept {
    try {
        if (!state_->Valid()) return PULSE_ERROR_STATE;
        if (version != PULSE_DIAGNOSTICS_VERSION_1 && version != PULSE_DIAGNOSTICS_VERSION_2)
            return PULSE_ERROR_ABI;
        if (!out) return PULSE_ERROR_ARGUMENT;
        PulseDiagnosticsV2 table{
            sizeof(PulseDiagnosticsV2),
            version,
            state_.get(),
            State::GetLastError,
            State::ClearLastError,
            State::Log,
        };
        if (version == PULSE_DIAGNOSTICS_VERSION_1) {
            if (size < sizeof(PulseDiagnosticsV1)) return PULSE_ERROR_ARGUMENT;
            table.size = sizeof(PulseDiagnosticsV1);
            std::memcpy(out, &table, sizeof(PulseDiagnosticsV1));
            return PULSE_OK;
        }
        if (size < sizeof(PulseDiagnosticsV2)) return PULSE_ERROR_ARGUMENT;
        std::memcpy(out, &table, sizeof(PulseDiagnosticsV2));
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

void DiagnosticsAdapter::Close() noexcept {
    if (!state_ || GetCurrentThreadId() != state_->thread ||
        state_->closed.load(std::memory_order_acquire)) return;
    state_->closed.store(true, std::memory_order_release);
    try {
        std::lock_guard lock(state_->log_mutex);
        state_->log_writer = nullptr;
    } catch (...) {}
}

bool DiagnosticsAdapter::CallbackActive() const noexcept {
    return state_ && state_->callbacks > 0;
}

} // namespace pulse::extensions::native
