/*
    SPDX-FileCopyrightText: 2026 radishsprouts
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mlt {
class Consumer;
}

/** @brief Runs the render thread of an MLT consumer in a QThread instead of a plain pthread.
 *
 *  The producers and transitions that draw with Qt (titles, images, qtblend) attach Qt data to the thread that renders.
 *  With MinGW, the thread locals of a pthread are released before Qt cleans up this data, so each end of such a thread
 *  raised an access violation inside Qt6Core. Windows survives it, but writes a crash dump first (10 to 15 seconds)
 *  while the main thread waits in mlt_consumer_stop.
 *
 *  Only the consumers with real_time 1 or -1 use this thread. Call it once per consumer, before starting it.
 */
void useQtRenderThread(Mlt::Consumer &consumer);
