/*
    SPDX-FileCopyrightText: 2026 radishsprouts
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mltrenderthread.h"

#include <QThread>

#include <mlt++/MltConsumer.h>
#include <mlt++/MltEvent.h>

static void createThread(mlt_properties, void *, mlt_event_data data)
{
    auto *request = static_cast<mlt_event_data_thread *>(Mlt::EventData(data).to_object());
    if (!request || !request->thread) {
        return;
    }
    const auto function = request->function;
    void *argument = request->data;
    QThread *thread = QThread::create([function, argument]() { function(argument); });
    thread->setObjectName(QStringLiteral("MltRender"));
    // MLT gives this pointer back when it asks to join
    *request->thread = thread;
    thread->start();
}

static void joinThread(mlt_properties, void *, mlt_event_data data)
{
    auto *request = static_cast<mlt_event_data_thread *>(Mlt::EventData(data).to_object());
    if (!request || !request->thread) {
        return;
    }
    if (auto *thread = static_cast<QThread *>(*request->thread)) {
        thread->wait();
        delete thread;
    }
}

void useQtRenderThread(Mlt::Consumer &consumer)
{
    // Not kept as Mlt::Event: the two listeners must live as long as the consumer. If only the one for join was removed,
    // MLT would treat the QThread as a pthread.
    mlt_properties properties = consumer.get_properties();
    mlt_events_listen(properties, properties, "consumer-thread-create", mlt_listener(createThread));
    mlt_events_listen(properties, properties, "consumer-thread-join", mlt_listener(joinThread));
}
