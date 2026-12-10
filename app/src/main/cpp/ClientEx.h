/*
 * Copyright (c) 2022  Gaurav Ujjwal.
 *
 * SPDX-License-Identifier:  GPL-3.0-or-later
 *
 * See COPYING.txt for more details.
 */

#ifndef AVNC_CLIENTEX_H
#define AVNC_CLIENTEX_H

#include <jni.h>
#include "Cursor.h"

struct H264State;
struct AudioState;

/**
 * We attach some additional data to every rfbClient.
 * ClientEx is used as wrapper for this data.
 */
struct ClientEx {
    // Reference to managed `VncClient`
    jobject managedClient;

    // Although frame width & height are maintained in rfbClient, those values
    // are modified before our MallocFrameBuffer callback is triggered, and
    // we cannot protect them with a mutex. So we maintain the framebuffer
    // size here, protected with fbMutex.
    int fbRealWidth;
    int fbRealHeight;

    // Cursor data used for client-side cursor rendering
    Cursor *cursor;

    // Open H.264 decoder state (managed by H264Extension.h)
    H264State *h264;

    // Native Opus + AAudio state (managed by AudioExtension.h)
    AudioState *audio;

    // Whether user explicitly requested Raw encoding
    bool useRawEncoding;

    // Optional extensions configured per ServerProfile
    // audioMode: 0 = off, 1 = client_only (mute host), 2 = both
    int audioMode;
    bool privacyMode;
    uint16_t privacyWidth;
    uint16_t privacyHeight;
    uint16_t privacyScalePct;
    bool enableTouch;
    bool touchNegotiated;
    bool enableAutoIme;

    // Pipelined streaming (ContinuousUpdates -313 + Fence -312) & HostControl
    bool continuousUpdatesSupported;
    bool continuousUpdatesEnabled;
    bool updatesPaused;
    bool hostControlNegotiated;

    // Protects modification to framebuffer & cursor
    MUTEX(mutex);

    // Serializes socket/TLS writes between sender and receiver threads
    MUTEX(sendMutex);
};

const int ClientExTag = 1;

ClientEx *getClientExtension(rfbClient *client) {
    return (ClientEx *) rfbClientGetClientData(client, (void *) &ClientExTag);
}

void setClientExtension(rfbClient *client, ClientEx *ex) {
    rfbClientSetClientData(client, (void *) &ClientExTag, ex);
}

/**
 * Returns reference to managed `VncClient` associated with given rfbClient.
 */
jobject getManagedClient(rfbClient *client) {
    return getClientExtension(client)->managedClient;
}

/**
 * Associate given rfbClient & managed `VncClient`.
 */
void setManagedClient(rfbClient *client, jobject managedClient) {
    getClientExtension(client)->managedClient = managedClient;
}

/**
 * Create new ClientEx and assign it to given client.
 */
ClientEx *assignClientExtension(rfbClient *client) {
    auto ex = (ClientEx *) malloc(sizeof(ClientEx));
    if (ex) {
        INIT_MUTEX(ex->mutex);
        INIT_MUTEX(ex->sendMutex);
        ex->cursor = nullptr;
        ex->h264 = nullptr;
        ex->audio = nullptr;
        ex->useRawEncoding = false;
        ex->audioMode = 0;
        ex->privacyMode = false;
        ex->privacyWidth = 0;
        ex->privacyHeight = 0;
        ex->privacyScalePct = 100;
        ex->enableTouch = false;
        ex->touchNegotiated = false;
        ex->enableAutoIme = false;
        ex->continuousUpdatesSupported = false;
        ex->continuousUpdatesEnabled = false;
        ex->updatesPaused = false;
        ex->hostControlNegotiated = false;
        setClientExtension(client, ex);
    }
    return ex;
}

/**
 * Free all resources related to client extension.
 */
void freeClientExtension(rfbClient *client) {
    auto ex = getClientExtension(client);
    if (ex) {
        TINI_MUTEX(ex->sendMutex);
        TINI_MUTEX(ex->mutex);
        freeCursor(ex->cursor);
        free(ex);
        setClientExtension(client, nullptr);
    }
}

#endif //AVNC_CLIENTEX_H
