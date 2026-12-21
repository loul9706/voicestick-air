#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define WIFI_PROFILE_LIMIT 8

typedef struct {
    char ssid[33];
    char password[65];
} wifi_profile_t;

/* NVS key profiles_v1. Most recently successful network first. */
typedef struct {
    uint8_t count;
    wifi_profile_t entries[WIFI_PROFILE_LIMIT];
} wifi_profiles_t;

static inline int wifi_profiles_find(const wifi_profiles_t *profiles, const char *ssid)
{
    for (int i = 0; i < profiles->count; ++i) {
        if (strcmp(profiles->entries[i].ssid, ssid) == 0) return i;
    }
    return -1;
}

static inline bool wifi_profiles_valid(const wifi_profiles_t *profiles)
{
    if (profiles->count > WIFI_PROFILE_LIMIT) return false;
    for (int i = 0; i < profiles->count; ++i) {
        const wifi_profile_t *entry = &profiles->entries[i];
        if (!entry->ssid[0] || !memchr(entry->ssid, 0, sizeof(entry->ssid)) ||
            !memchr(entry->password, 0, sizeof(entry->password)) ||
            wifi_profiles_find(profiles, entry->ssid) != i) return false;
    }
    return true;
}

static inline bool wifi_profiles_remove(wifi_profiles_t *profiles, const char *ssid)
{
    int i = wifi_profiles_find(profiles, ssid);
    if (i < 0) return false;
    --profiles->count;
    memmove(&profiles->entries[i], &profiles->entries[i + 1],
            (profiles->count - i) * sizeof(wifi_profile_t));
    memset(&profiles->entries[profiles->count], 0, sizeof(wifi_profile_t));
    return true;
}

static inline bool wifi_profiles_remember(wifi_profiles_t *profiles, const wifi_profile_t *entry)
{
    if (profiles->count && !strcmp(profiles->entries[0].ssid, entry->ssid) &&
        !strcmp(profiles->entries[0].password, entry->password)) return false;
    wifi_profile_t copy = *entry;
    wifi_profiles_remove(profiles, copy.ssid);
    if (profiles->count < WIFI_PROFILE_LIMIT) ++profiles->count;
    memmove(&profiles->entries[1], profiles->entries,
            (profiles->count - 1) * sizeof(wifi_profile_t));
    profiles->entries[0] = copy;
    return true;
}

/* A failed AP must not starve other networks, including hidden SSIDs. */
static inline int wifi_profiles_next(const wifi_profiles_t *profiles, uint8_t attempted,
                                     const int8_t rssi[WIFI_PROFILE_LIMIT])
{
    int best = -1;
    for (int i = 0; i < profiles->count; ++i) {
        if (attempted & (1u << i)) continue;
        if (best < 0 || rssi[i] > rssi[best]) best = i;
    }
    return best;
}
