#pragma once

#include <SzpontSession/session_settings.h>
#include <X11/Xlib.h>
#include <stdint.h>

// Local LP64 X11 protocol. The selection dies with the desktop connection;
// the inherited nonce distinguishes sessions even if XIDs are recycled.
namespace SzpontSession {
inline constexpr char activation_atom[] = "_SZPONT_ACTIVE_PROFILE_V1";
inline constexpr char retry_atom[] = "_SZPONT_RETRY_PROFILE_V1";
inline constexpr char activation_env[] = "SZPONT_DESKTOP_SESSION";

enum class Activation : uint32_t { Applied = 1, NoDPMS, Rejected, Restored, RestoreFailed };

struct ActiveProfile {
    uint32_t protocol{1}, uid{}, owner{}, sequence{};
    uint64_t session{};
    file_version_t parent{}, attempted{}, active{};
    Activation result{Activation::Rejected};
    uint32_t known{};
    session_settings_t values{};

    bool matches(const file_version_t &directory, const file_version_t &version) const {
        return session_same_object(&parent, &directory) && session_same_version(&attempted, &version);
    }

    bool applied() const { return result == Activation::Applied || result == Activation::NoDPMS; }

    bool valid() const {
        char id[24];
        snprintf(id, sizeof(id), "%lu", (unsigned long)session);
        const char *expected = getenv(activation_env);
        if (protocol != 1 || !owner || !sequence || !session || !expected || strcmp(id, expected) ||
            uid != geteuid() || session_system_only() || result < Activation::Applied ||
            result > Activation::RestoreFailed || known > 1) return false;
        if (!known) return !applied() && result != Activation::Restored;
        if (result == Activation::RestoreFailed || (applied() && !session_same_version(&active, &attempted))) return false;
        if (strncmp(values.lang, "LANG=", 5) || strncmp(values.zone, "TZ=", 3) ||
            strncmp(values.layout, "XKB_DEFAULT_LAYOUT=", sizeof("XKB_DEFAULT_LAYOUT=") - 1) ||
            !memchr(values.lang, 0, sizeof(values.lang)) || !memchr(values.zone, 0, sizeof(values.zone)) ||
            !memchr(values.layout, 0, sizeof(values.layout))) return false;
        session_settings_t parsed{};
        const auto &input = values.input;
        return session_setting(&parsed, "LANG", values.lang + 5) && session_setting(&parsed, "TZ", values.zone + 3) &&
               session_setting(&parsed, "XKB_DEFAULT_LAYOUT", session_layout(&values)) &&
               session_dpms_index(values.dpms_minutes) >= 0 && input.repeat >= 0 && input.repeat <= 1 &&
               input.acceleration >= 1 && input.acceleration <= 8 && input.threshold >= 0 && input.threshold <= 20 &&
               input.delay_ms >= SESSION_DELAY_MIN && input.delay_ms <= SESSION_DELAY_MAX &&
               input.rate_hz >= SESSION_RATE_MIN && input.rate_hz <= SESSION_RATE_MAX;
    }

    // Retry identifies a published snapshot, never supplies any setting.
    bool requested(const XClientMessageEvent &event) const {
        const auto *words = event.data.l;
        return sequence && event.format == 32 && uint32_t(words[0]) == uint32_t(session) &&
               uint32_t(words[1]) == uint32_t(session >> 32) && uint32_t(words[2]) == uid &&
               uint32_t(words[3]) == owner && uint32_t(words[4]) == sequence;
    }
};
} // namespace SzpontSession
