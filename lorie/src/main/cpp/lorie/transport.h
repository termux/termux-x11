#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <android/native_window.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Binder access of a process that is not an Android application: one transport is loaded per process,
 * it hosts a single local binder whose transactions go to the given handler and sends broadcasts
 * recorded by `CmdEntryPoint --client-info`. A transport that failed to load leaves nothing behind;
 * a loaded one cannot be swapped for another in the same process.
 */
typedef enum {
    LORIE_TRANSPORT_NDK,
    LORIE_TRANSPORT_LIBBINDER,
    LORIE_TRANSPORT_ART,
    LORIE_TRANSPORT_APP_PROCESS,
    LORIE_TRANSPORT_COUNT,
} lorieTransport;

typedef struct lorieParcel lorieParcel;

/* Runs on a binder thread; returns false for unknown codes */
typedef bool (*lorieTransactHandler)(uint32_t code, const lorieParcel *in, lorieParcel *out);

extern const char *const lorieTransportNames[LORIE_TRANSPORT_COUNT];

bool lorieTransportLoad(lorieTransport transport, const char *descriptor, lorieTransactHandler handler);
/* Tries the "|"-separated alternatives of the recording in order; text replaces the placeholder of a recording that has one */
bool lorieTransportSendBroadcast(const char *recording, const char *text);

int32_t lorieParcelReadInt32(const lorieParcel *parcel);
/* Returns a malloc'ed string or NULL */
char *lorieParcelReadString(const lorieParcel *parcel);
/* Reads a nullable Surface; returns an acquired window or NULL */
ANativeWindow *lorieParcelReadSurface(const lorieParcel *parcel);
void lorieParcelWriteNoException(lorieParcel *parcel);
void lorieParcelWriteInt32(lorieParcel *parcel, int32_t value);
/* Writes a nullable ParcelFileDescriptor holding a duplicate of fd; -1 writes null */
void lorieParcelWriteFileDescriptor(lorieParcel *parcel, int fd);

#ifdef __cplusplus
}
#endif
