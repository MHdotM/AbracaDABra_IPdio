/*
 * This file is part of the AbracaDABra project
 *
 * MIT License
 *
 * Copyright (c) 2019-2026 Petr Kopecký <xkejpi (at) gmail (dot) com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "webserver.h"

#include <algorithm>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLoggingCategory>

#include "audiostreamer.h"
#include "config.h"
#include "dabcliapp.h"

Q_LOGGING_CATEGORY(webServer, "WebServer", QtInfoMsg)

WebServer::WebServer(DabCliApp *app, AudioStreamer *streamer, QObject *parent)
    : QObject(parent), m_app(app), m_streamer(streamer)
{
    m_server = new QTcpServer(this);
    connect(m_server, &QTcpServer::newConnection, this, &WebServer::onNewConnection);
    connect(m_streamer, &AudioStreamer::audioChunk, this, &WebServer::onAudioChunk, Qt::QueuedConnection);
    m_streamIdleTimer = new QTimer(this);
    m_streamIdleTimer->setSingleShot(true);
    connect(m_streamIdleTimer, &QTimer::timeout, this, &WebServer::onStreamIdleTimeout);
}

bool WebServer::listen(const QHostAddress &address, quint16 port)
{
    return m_server->listen(address, port);
}

void WebServer::onNewConnection()
{
    while (m_server->hasPendingConnections())
    {
        QTcpSocket *socket = m_server->nextPendingConnection();
        m_clients.insert(socket, ClientState());
        connect(socket, &QTcpSocket::readyRead, this, &WebServer::onReadyRead);
        connect(socket, &QTcpSocket::disconnected, this, &WebServer::onSocketDisconnected);
    }
}

void WebServer::onReadyRead()
{
    QTcpSocket *socket = qobject_cast<QTcpSocket *>(sender());
    if (nullptr == socket)
    {
        return;
    }
    auto it = m_clients.find(socket);
    if (it == m_clients.end())
    {
        return;
    }
    it->buffer.append(socket->readAll());
    tryProcessRequest(socket);
}

void WebServer::onSocketDisconnected()
{
    QTcpSocket *socket = qobject_cast<QTcpSocket *>(sender());
    if (nullptr == socket)
    {
        return;
    }
    m_streamClients.remove(socket);
    if (m_streamClients.isEmpty() && m_app->isStreamDecoupled())
    {
        m_streamIdleTimer->start(6000);
    }
    m_clients.remove(socket);
    socket->deleteLater();
}

void WebServer::tryProcessRequest(QTcpSocket *socket)
{
    auto it = m_clients.find(socket);
    if (it == m_clients.end())
    {
        return;
    }
    ClientState &state = it.value();

    int headerEnd = state.buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0)
    {
        if (state.buffer.size() > 64 * 1024)
        {
            sendError(socket, 431, "Request Header Fields Too Large", "Request too large");
        }
        return;
    }

    QByteArray headerPart = state.buffer.left(headerEnd);
    QList<QByteArray> lines = headerPart.split('\n');
    if (lines.isEmpty())
    {
        sendError(socket, 400, "Bad Request", "Malformed request");
        return;
    }

    QList<QByteArray> requestParts = lines.at(0).trimmed().split(' ');
    if (requestParts.size() < 2)
    {
        sendError(socket, 400, "Bad Request", "Malformed request line");
        return;
    }
    QString method = QString::fromLatin1(requestParts.at(0)).toUpper();
    QString path = QString::fromLatin1(requestParts.at(1));

    qint64 contentLength = 0;
    QHash<QByteArray, QByteArray> headers;
    for (int i = 1; i < lines.size(); ++i)
    {
        QByteArray line = lines.at(i).trimmed();
        int colon = line.indexOf(':');
        if (colon <= 0)
        {
            continue;
        }
        QByteArray name = line.left(colon).trimmed().toLower();
        QByteArray value = line.mid(colon + 1).trimmed();
        headers.insert(name, value);
        if ("content-length" == name)
        {
            contentLength = value.toLongLong();
        }
    }

    int bodyStart = headerEnd + 4;
    if (state.buffer.size() - bodyStart < contentLength)
    {
        // wait for the rest of the body to arrive
        return;
    }

    QByteArray body = state.buffer.mid(bodyStart, int(contentLength));
    state.buffer.clear();

    handleRequest(socket, method, path, body, headers);
}

void WebServer::handleRequest(QTcpSocket *socket, const QString &method, const QString &path, const QByteArray &body,
                               const QHash<QByteArray, QByteArray> &headers)
{
    QUrl url(path, QUrl::TolerantMode);
    QString p = url.path();

    if ("GET" == method && ("/" == p || p.isEmpty()))
    {
        sendResponse(socket, 200, "OK", "text/html; charset=utf-8", indexHtml().toUtf8());
        return;
    }

    if ("GET" == method && "/api/status" == p)
    {
        sendJson(socket, QJsonDocument(m_app->statusJson()));
        return;
    }

    if ("GET" == method && "/api/channels" == p)
    {
        QJsonObject o;
        o["channels"] = DabCliApp::channelsJson();
        sendJson(socket, QJsonDocument(o));
        return;
    }

    if ("GET" == method && "/api/stationlist" == p)
    {
        QJsonObject res;
        QJsonArray stations;
        bool scanned = false;
        QFile f(QStringLiteral("/opt/dab-radio/radio_state.json"));
        if (f.open(QIODevice::ReadOnly))
        {
            QJsonParseError perr;
            QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &perr);
            if (QJsonParseError::NoError == perr.error && doc.isObject())
            {
                QJsonObject state = doc.object();
                stations = state.value(QStringLiteral("stations")).toArray();
                scanned = state.value(QStringLiteral("stations_scanned")).toBool(false);
            }
        }
        res[QStringLiteral("stations")] = stations;
        res[QStringLiteral("stations_scanned")] = scanned;
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("POST" == method && "/api/stationlist" == p)
    {
        QJsonParseError perr;
        QJsonDocument doc = QJsonDocument::fromJson(body, &perr);
        if (QJsonParseError::NoError != perr.error || !doc.isObject())
        {
            sendError(socket, 400, "Bad Request", "Invalid JSON body");
            return;
        }
        QJsonObject reqObj = doc.object();
        QJsonArray stations = reqObj.value(QStringLiteral("stations")).toArray();
        bool scanned = reqObj.value(QStringLiteral("stations_scanned")).toBool(true);

        QJsonObject state;
        QFile rf(QStringLiteral("/opt/dab-radio/radio_state.json"));
        if (rf.open(QIODevice::ReadOnly))
        {
            QJsonParseError rerr;
            QJsonDocument rdoc = QJsonDocument::fromJson(rf.readAll(), &rerr);
            if (QJsonParseError::NoError == rerr.error && rdoc.isObject())
            {
                state = rdoc.object();
            }
            rf.close();
        }

        state[QStringLiteral("stations")] = stations;
        state[QStringLiteral("stations_scanned")] = scanned;

        QDir().mkpath(QStringLiteral("/opt/dab-radio"));
        QFile wf(QStringLiteral("/opt/dab-radio/radio_state.json"));
        if (!wf.open(QIODevice::WriteOnly | QIODevice::Truncate))
        {
            sendError(socket, 500, "Internal Server Error", "Cannot write radio_state.json");
            return;
        }
        wf.write(QJsonDocument(state).toJson(QJsonDocument::Indented));
        wf.close();

        QJsonObject res;
        res[QStringLiteral("ok")] = true;
        res[QStringLiteral("count")] = stations.size();
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("POST" == method && "/api/tii/update" == p)
    {
        QString err;
        if (!m_app->requestTiiDbUpdate(&err))
        {
            sendError(socket, 409, "Conflict", err);
            return;
        }
        QJsonObject res;
        res[QStringLiteral("ok")] = true;
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("POST" == method && "/api/stream" == p)
    {
        QJsonParseError perr;
        QJsonDocument doc = QJsonDocument::fromJson(body, &perr);
        if (QJsonParseError::NoError != perr.error || !doc.isObject())
        {
            sendError(socket, 400, "Bad Request", "Invalid JSON body");
            return;
        }
        QJsonObject o = doc.object();
        uint32_t sid = 0;
        if (o.value("sid").isString())
        {
            sid = o.value("sid").toString().toUInt(nullptr, 0);
        }
        else
        {
            sid = uint32_t(o.value("sid").toDouble());
        }
        uint8_t scids = uint8_t(o.value("scids").toInt(0));
        QString channel = o.value("channel").toString();
        bool decoupled = false;
        QString err;
        if (!m_app->requestStreamService(channel, sid, scids, &decoupled, &err))
        {
            sendError(socket, 409, "Conflict", err);
            return;
        }
        if (decoupled && m_streamClients.isEmpty())
        {
            m_streamIdleTimer->start(6000);
        }
        else if (!decoupled)
        {
            m_streamIdleTimer->stop();
        }
        QJsonObject res;
        res["ok"] = true;
        res["decoupled"] = decoupled;
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("POST" == method && "/api/stream/stop" == p)
    {
        m_streamIdleTimer->stop();
        m_app->requestStreamStop();
        QJsonObject res;
        res["ok"] = true;
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("GET" == method && "/api/stream/slideshow" == p)
    {
        QByteArray data;
        QString contentType;
        if (!m_app->currentStreamSlide(&data, &contentType))
        {
            sendError(socket, 404, "Not Found", "No slide available yet");
            return;
        }
        sendResponse(socket, 200, "OK", contentType.toLatin1(), data);
        return;
    }

    if ("GET" == method && "/api/epg" == p)
    {
        sendJson(socket, QJsonDocument(m_app->epgJson()));
        return;
    }

    if (("GET" == method || "HEAD" == method) && p.startsWith("/apple-touch-icon") && p.endsWith(".png"))
    {
        static const QByteArray icon = QByteArray::fromBase64(
            "iVBORw0KGgoAAAANSUhEUgAAALQAAAC0CAIAAACyr5FlAAAXIklEQVR42u2dXYxV13XHp41kNYqVRn5wRCX3JVaLlYeqoqat1DyRVAXqyMJqHWK1D43s4BTZ"
            "RaAIxBsBSxGqFJpYoVYfsUQSyTa4qLLiEAIOmBnPMB6KGbAZG2NBPYQokxh/KJXV3/BvVrb3x5lzzj137gyzlpau7se552v/zlprf6099KGLS0GG/Ba4OBwu"
            "DoeLw+HicLg4HC4Oh4vD4eJwuDgcLg6Hi4vD4eJwuDgcLg6Hi8Ph4nC4OBwuDoeLw+HicLi4OBwuDoeLw+HicLg4HC4Oh4vD4eJwuMy3/Op/r7/53tmRXxx8"
            "+u1vPn7xiztf++w3XlvBe4djicrMr6cvvjt69OdP7L+yGSCgYeu55dJdr/0Ruu3cMn51OJYQDZiHlAYpBiNU+GAzh+PmdxZ7L2167MLaiIbtr65AoSTCwuG4"
            "OeXtDy6f/tXYgemnMQ/Q8PVzf7HxlT9GQxpSzcKBW+kq7HA4BmYe5CwoyN2vP7x58vMGBKXOe7TERGQ5BBBMyMWAFzt3OBaxs9h2fj3F/9Uzs0AIhVSzQPBq"
            "/gUgoAFL8+TlDeyWnWOBvCq7yJwFNGAe/vmVL0CDVMUvg1EHjjDmABGiCtEAcF3ZCYej7zULSgsa9lzcDQ0Pv7LGaECBAxpMK7CQwoHCDuDAPOAvqKPijDjK"
            "/FyOw9GZs4AGnIUBAQqmokFvqoGwsAMa2OE8mAeHoy/OAvMADV/573Vfevlv0IfO3AMZ0pCMlJLQcijsUOSBs8A8sOf5NA8OR6/mwWh4ZPLRB8/cLxoERKgl"
            "OEIgwrADtghHzDwstAt3OIrOAiC+/eZBaED/4fTfiwbeYCpQENEbdE44DAj4kLOY5+jB4ejGWeyc+i40PDDxwH3j968du5dXgOAjNEiNiWo4LPJY4ObB4cjX"
            "LMxZPDq5Z/3EP60e+5IUIKAhUhAxs5GFA7siGoAD88Bu2fmgYkmHo7GzGP/l24eujuAsoGHd+JZ7Tj0oGnjzdy9/BT5MIyz0GhmPMPKQeYAGgOu2Jcrh6K+z"
            "MBrWjG36wuhDUoBYN/41FCwiTc2GWQ4DAkRkHgZY1XQ4msn0B+/LPOycegogVo9t/+vRLZ8b+TI0QAb6xVMbxYRpREZkPBR5oNBALCJnAXALPJZ0ODLO4m9P"
            "7f7z4a9LwQIVE6bAYRrCISB4Aw0WiqqqcnObh5sKDkoIZyEaHjn3TEgDump0O4rBkM0owRFZDgtF4QMaqLAsHfOw6OGQs/jOpZdFA7ri5A7RwJu/GvmGvhQZ"
            "plk4xAcBh0Ue0IDJATXFkkvNPCw+OMxZEDqsOfXMX458864Tj0mhgY8oTIQakZHCYaEo1gIazDw4DYsAjrPvvAcNu6YmMA8A8acn/82A+LPhf+Ujr8KiGo7Q"
            "p1jwQVUlNA9e8AsdjtBZQMNnT/z7XSf2Ljv2LV5RaFhxcvZVChnSFA7zKWHwAR83zMNTAMdR3DwsdDhEw74r1zZOjkPDncf3f+an+z59dB9ALD/xHyh8mBoW"
            "IRkRHBZ5SEHEzcOigYPnFWdxYPoazuLe8ZN3Dz97xws/gAYpZJi2gwMasDrQgHnwWHIRwIF5OHR1BhowD9DwB8cO3nrke1KAwFqYRmQ0hQOV4zAFlEgVeDbV"
            "PRd396h7L21qofuvbK7QJy9vyH5UH28/evU6g2N45rrMw7Jjz9165OAtP/o+r7cf/U/gQDEYpqHB6AWO1K1k1SopWbXulVDVDhapNZyX9KEz96R99HVUg32y"
            "Gs1Yyeq2c8ts6LmGC118d3ShwIHXWDV24fePHP7d5/8Lve0nz6EgAhP9hiMKSMPaSqkRDC01n4cdb1HfW9hln/baZ7vsw1Ed4QCwSGsOMLbR56Gm05k0HRJQ"
            "oARbMkg4cB8rh8+HTJiChXQe4KjZzlHdfF7R8Wa9stVd9tXDBKNx542YSAegR9MhU1BkUUCkF18z1DrS3Prq5Y/98AR665GjqMMRwoFuO7++NHq0ZDmqZzGl"
            "rIQzmlDMRjr7jS9bm5ChdiEnfsSwQPEpqMMRwqG2V+pQM7+e7p+yf5t0j/0QJeZl9Np63v1QCzJwJZDxiSMvOhzVbmWeBwXCIkYCV2JWRFGI+GhhP4aaHt7I"
            "+L3Dxx2OCstBeMHrQJpesBM2WdL4QJvWYprBseHsW0ZGh3C0bgTrEA4bz9GV5eD1gYmVey9tGkj7FUZLXibkA6PSCNahRnWTjz3/krDoEI5lx75lOv9wRO0c"
            "aQ22x9oKfBB8DIQPIpKQD8WnjYKPBnDIoXQLx6eP7ts4OT7+y7fRXVMT6nKbHzggAxrWjW85dHVEs1QemXw0y0cvcOBcdr/+8KDavwlXQ7fS1HgMNTIb0k7g"
            "uPP4fsgAiI8eZcTsR1/hkM2AjHCsF3cNPu4bv780+rxdO8cAjQdCHBo6l0aRaV047pt4o1s41M9C3Sc60JpTz2A8ws76PsHxuZEvH5h+OnkGRtaO3dstHBiP"
            "QUUekicvbzA+eMPHLuGgCG8/eqZDOGQ27h5+Nj3WI+eewXjMDxygEB2dRzz1LJ20kA5wOCqVFFVupQQiNU+mFhwHpq8ZGR3CgZFYInBgPHrv6ehFrPFDWvNk"
            "asEx21LucPQGR4e5Y9u1fISepebJ1IJjtrHc4egNjgHWWdTsEVqOmmFHLTiWHz/jcPQIx+bJzw8w7KAiRqgRVmg7gyOMRpcmHKa9dNm3HtZKiKCxXr2HHfIs"
            "gNIZHJ88MraQ4cjOaOoQjnCwTy9wtOuH239l88ZXbrsxMOy2+rXQ6gotr53B8fHDp5vCYSPBUBtAChk2gLQrOKJBgTYSrEc4bDCYjRE045FS0j84sBYwYcPA"
            "eN86sF0QcNgYUhQ+7h5+FghQ3oiJWw4/odHnLeAQFitO7vjDF7aiMhuPTu7RFGrNm/2TF/9F81bawaEWUs2s570m10t5b1kYwsxP/YMDFJRcUHBsPbe8tfEY"
            "PBwaSQofGyfHD12dmf7g/bAlX/NWdk1NAAqItGsEgwkg2Dn1FAUZ7p832v+33zzIBoZIUzjEBLQdmH46mu6gwTs8zXsu7jZEHI654eBVWHzn0st1unbYDMuR"
            "blkBh+ZF1tw/BS9EmsKBhahTilAiROpkE+wKjkaN3wsFDpFx7/jJtK+kqWTh0LxZfmq0fxjCwABBfTiaCjAp/5PDUYQDMvAjndTIUzhkMyjmdjvEO4R8dAuH"
            "TMi28+vhIxwG5nAc75yMFA7e8JEve9knEBgfncOhYTUEpxr95XD8Fg55kw7b8kI4eMVmZCs1TYUoFRrWjW/pBxyyH+5WXkpHCp59572K7lyMCvSgvNl35dqc"
            "QUPqVkoNi4QUlhgO5Y98rIhV2UZp4+rDwaFtCQTLK1rhvx6YWOm1lVksPnHkRcxGNJTLZHjm+mx99UZrx415s9/TmzuP7weROnDIoVA3yW5GlZXKCNVa6iOh"
            "rhrdXipygkczHnPCAWTQoNYOqc2J5ftSLwkMadB5/yzH/iubFwEcmtSUtQSPX/qZJlKr7VzN59YwesvhJypilMitZPdPoYLFipM71PAVqhrBcCIVxkODzivg"
            "0HhBgIimyEqVhDRrz0Z+cVDGoz4cypSa1Yvvjt5oO48tB9/r10j5soK/+YMDswEc2TLGZkCGelXSvhUhAh8lk2BwlOJQbAZkVKd9go9swavmMiccIsN6WKKO"
            "N/HBNlmqolmQ1XDIMFTPsq+YMav5bZGW/M68woFPIaRIN9bU6mXHnit1vMl+fOan+7JWIYQjW3iYB6LUajjUcJ4afx7TOQPSdBhp2mUPH1iIdAgqsvfSpqzx"
            "SOHAzPzj6TvaTaouLQ2Jlvpf5jsgTUPRQ1dnQjIqemVLxsPguOvEXoxEyWxUd9nLeKTOhSebmEOepQRHOgA9O55DzqUiLJ0TDgUoFVkY5pxLnaZg0NTqxy6s"
            "HSQc+JTlx8+kjz6OpiYc1R1vGoCe7p/yrgkHwQcRRjns2JKFA9OSLplQGuwDH6mnKIUdKRzYGBxHazhKlkOZFwYGhwIO4EjrjVRZu4Kj9Kt8Sh04cEBN4ag/"
            "EkyRRzoAhz1EC7yV4GDLdN3QmskXUrVRXriV7LAgh2NuOHZOfXeBwCEzk6bomJOSKL9PlOinNODjZnArfGluJYVv59RTPbqVEI40omzqVtKpbHxT061YGFTK"
            "vcFP2aps9V8WSgtpGpBSf6kfkGYb0DTjTdMh07YEtXC0DkhDOLAQ2Q1qBqQaEpYWRv2A9KZtPi9VZblZdw8/W12VtemQKVvQoLnU1VVZpT+vgEOJrbPtVAYH"
            "r1nTQunWrMpmDfiei7v7B8fiaD6vaASDmFt+9P1SNkFrBMuaDU2ktrbzbCOYGY/qRrBSI+lv4NBE6q9lG8LTRrAQDmskzdrwRo1gN23HWykmRSh4ayQN4QAL"
            "XiGj1AVvjRzKg54NOz68MYrMms9t9LmNQYeMii5+g0MpGLLGCZMDDdZ8HqWaVA9LtqRLAceSg0Oe5fFLP8v+hfKDCXW5QQlORH1vadqFsIErzN9S3fFGoWqY"
            "cTj0XONGSzYjhYM32VZw8SH7oSGlYZJavi91FO9+/WGH47h5lmydRcL3FK1SnmsMOlhU9O+rnhJm9qkwHrZ/G3eulPhzThwyOCoSMYSWQKtQ23peFZk2zGw4"
            "HL8d7NPJMDCKOU371MkwsGo45Fx6X2KB2EXprR2OeJhgyVPUFGJYraqR5gTTYLCSc+kKDqxCj2n/bixivdKnJuQHGO9+Y7pHMiqyCXbIRwqH8dFuojNUWaix"
            "FOGYcyK1+Zemzx9FTog6Zx5Sm5rQe1pPG+8TppoUH9Rdmybvmk1tcGPoeZ8mUl98d9SmQ6KlfpM60q+J1HOmYLjtJ8+JD7bMDvLI1k2IQKnW1s9DCh8EnjVH"
            "BWscYVTYxLBrxjaphSPNQ0qVBESIOusgyDZEsraYRv9m2SvjrAb+9JIBpl8pGFaPT9WcDqkVFKihYBKomKR3mS/3XbkGFpouqyV5amYw1hqRmg7J/rNLM2nJ"
            "WcyDararx7abMcdrhGYjzWCsJLVq3sD7ZNeV5YjsEIDUSNooP0drs6cE571EzVHOyS7haJT2admxWUTUCEYNVkPPUc2lvuOFH2jGvXpYmqa3Vq+KEFEjmMad"
            "a1GmaCK1ut/UTI5q9VCbnVBKby0TEi1RLtVc6nA5+8WS2SdMOFl/lHItOMIkpHVSMMCH+lZsur00zMLQ1UpN4dDzbAoGrWWvSU0hGRW5z8PFeKLR59aCvrhy"
            "goXRKFozj3EtOLCHYdjRInlLdmm3ThLjR23npeQtYNE6MX7FGk014Rhsnto0j3HNDPl1k9TOpsTvNEnt4lo1oce0T70EHL0LRis0GzUDjgZwDM9cX8pwtE4Y"
            "Bxalzv35kSiPYKPc+A0S489muO46Mf5SWOOtdTawTiRs3lDzV/1aTwM4zHg4HDXhkNmgmjMoMqiVREtqNJpN2WwxHi361/liPDclHFqsaYBZz5WGMFyMp37W"
            "8zZw+DJejSzHoCopeLHIm7Rb5q3xAoBn33lvtqvFFwCcC47SfMm+CoZBdZMozqif77wnOBR8iA+HowKOeVsmQS36HO7JyxtkIdKlIdslbmi56DD2QxOmHY4U"
            "DsjYdn69Ur7svbSpkVLAjRT3oa787LrDjdZI6AwO9XBuOPsWkUe6VrlbDrkVW6I8q9XJF1LNJlwIFy1PsYCbXgzYUI827dDVmVVjF9QZK+NhHSulqQktlg4N"
            "O2azcERt5+peKcFhY3xSOCyxdZr+vGnzuV5Lq5SXViyvmDpbPQvSmJAV4XsMRo8VpaFO3B6IbJwcV3+s9NYjB814aPR5Vs1mSDWjKdTUcqw4uSPSNP25dbmZ"
            "Cgu93nPqwVCNDI0yTzVsPg81TE8buZW04y3VOjPrs3Oms2pBKI7m6M+f6KT+PNRhZISjOTB9bdfUhProNei8qSpRumma2Km1rhvfEqkNK2+hRBXt9LELaztU"
            "UEAJPrATeJBum2KH+hpFg0sL5Y9Ntd2/5kdLk5470b725w196OLicLg4HC4Oh4vD4eJwuDgcLg5HX2WAI3WX2sUuMjgOTF+7/eiZDWffWgpkcJlcbCk9jsMR"
            "y6qxC7/zw3G0IgnMzSHTH7z/qR+PcqUrh887HA5HDAdmI4Jj66uX+Xjo6ozD4XB8BA78i0b/Lz9+xuFwOD4Cx74r1yBjPh3NYoVjeOb6UoNDxoModd4ejJYD"
            "jKFYtSzec8Z8TEtLqTj4VeuW19wt21MlKV1/ZDl4ZWP+VX0IfjU/zWnXOZBtzJa2DYdgP7re0hF1SqV7UjqKnZLtNgsHO68IOMLTY4e9V4OHWhO9enyK81ZR"
            "SS1W4hr4NfypukrGxUS7+vjh0+whvbnAgWn95JEx/pIegqcqLTCKShsIIxx2+C+UKK90YvzEBvyFK+K9Ljw8YriYIWfLKXHm4Tb8t3rBw91vTEenxNVxIf8/"
            "xP/5lwwOu/PpCWs8b3p6rRO1tYSDk45urhyhFeqOqf9RvoboV95k2yc0fz/ap2mElOCICiA8BHckQoobZDc9e868Lz3iMlQcLrrv9neLDTnP0iWULpwS1eVk"
            "/8IRdcIGh915EIzsojDK3hD+3noN+fZwqIS4O4AcYmtnpidAtS9tz08RyyLDdqXt75t4I9xbyIe5FXs42Ji/hI8sX4bOIi226EC8li42Mk4cghPgj7ooLpAn"
            "IQwVw1PiEDIJuvCUjxB09qZTSm1PCkd4wnxp20enZ4fmfTsX05PlCM+Sw9tzlpYQN9EKxkAG+dC2hxfANuxcP33qx6O2q/AQ3MfwmeDEVBjcjvDEzHJkTVH1"
            "UyU47IoiAxMFB+kpmWNSIYX+hRsinvgpOiW7kDpwmDvmL9HpcTidOQeqcJ19gYM7Et0IitBMd+po7aG3kMq+0fOXivgIr83+kn0aNFUzquuGcDRtijbLwXWV"
            "XI8SplXUMMVHuEHIUzYiCTeogMPCqehRDPkoFVa/4BCPlFP6q0DmVqbnasZDJWQk6cJSVewduXaDoxTlYZwjDgyOFs0DBkfFk2fPbqkeEZa0bosVasUpmTes"
            "gMMutiLwtEuojou7hCMy3Sayh3XgsIJnb2zPa6r6XjsU+HM2gulZCY2N4OCbkn2qA0fJbFjBVywQIBMo66IkrcZrxSlxgRaOlOAwLivqzIKs3eW3hyOKmVvD"
            "oVMvqX7liD3CUf14zRlzlA4XwlGxH6uRCQ5zNBVuLm3nKMFRcXqhZ2kRdgwMjjB2YVeUOq+h8o2+5BbYTRwUHKVHU3kW53TqZoEiy1FRYHZ/zH2ncKRhXEXE"
            "0+LyBwaHPRnZjVv3rcwzHGHBl8xAWNsUHBVBfRo8WR04hcMKvlQbN3arAVpwcITGtlT1oKSje7cA4bBGjrSu++FvciGZA7XE8PZltn3MfEEYT6RwhNhl400j"
            "rF1H7iDhCGueyqivWY28so1+ip6JBQhHWNLqJbCr4GGNmsYNDquwqHVEXSGo2ukVj0dNZ9l2jrAVkT8q37w6a8JGmpqrFXRWle2xtpLeI91c9hA2j0aVvZpw"
            "hO7c6oT9CEiN8rDHILqKLBxhO5g9HqhZgrRlMwuHtbRa1U/7CYP9di1g3VuO2XRyN0DOwqEKSOSb08crbByM9mM3opHl0HHbwaHDzdm/qlRH2V4SvrefoieY"
            "WxH2+IQKAZFLFRxpIwIAmfuIlJ33MgS1TZe9nqfsUWXDs0ZF3YzZtjzuAuhwB/lVvVxhDSWttWe5tF3pqbXilPMqtSFWy5yHS9EE3/AquC4Zecop2xbCWakX"
            "Ro06qrtlg0froMiGF/xFXUVqH1L/UY8jP3zeiovD4eJwuDgcLg6Hi8Ph4nC4OBwuDoeLw+HicLi4OBwuDoeLw+HicLg4HC4Oh4vD4eJwuDgcLg6Hi4vD4eJw"
            "uDgcLg6Hi8Ph4nC4OBwui1X+D3HQIxKE1ijbAAAAAElFTkSuQmCC"
        );
        sendResponse(socket, 200, "OK", "image/png", ("HEAD" == method) ? QByteArray() : icon);
        return;
    }

    if (("GET" == method || "HEAD" == method) && ("/favicon.png" == p || "/favicon-32x32.png" == p || "/favicon-64x64.png" == p))
    {
        static const QByteArray png = QByteArray::fromBase64(
            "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"
            "QmCC"
        );
        sendResponse(socket, 200, "OK", "image/png", ("HEAD" == method) ? QByteArray() : png);
        return;
    }

    if (("GET" == method || "HEAD" == method) && "/favicon.ico" == p)
    {
        static const QByteArray ico = QByteArray::fromBase64(
            "AAABAAEAICAAAAEAIACoEAAAFgAAACgAAAAgAAAAQAAAAAEAIAAAAAAAABAAAAAAAAAAAAAAAAAAAAAAAAD///8A////AP///wD///8A/v7+P/7+/n/+/v7/"
            "/v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/n/+/v4/////AP//"
            "/wD///8A////AP///wD///8A////P/7+/r/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v6/////P////wD///8A////AP///z/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/////P////wD///8A"
            "/v7+v/7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v6/////AP7+/j/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v4//v7+f/7+/v/29Nf/7eem/+fj"
            "lf/59+T/591//+nhjv/i2XD/7+u2/+bcev/+/v7/5t6E/+ffhv/7/fn//v7+//n35P/q45b//v7+/+fdf//i2nX/3dFP/+nik//i2nX/596B/+fgjP/w67P/"
            "4ddo/+DXaP/7+vH//v7+//7+/n/+/v7//v7+//Xz1P/r5Zv/5t+I//j23//l2nT/3NBM/+bcfP/h1Fv/49dp//z8+P/l23f/5Nx9//r67v/+/v7/+ffk/+Xd"
            "gP/7/Pb/5dp1//z9+//k2G3/5Nht//z9+//k2W//596B/+bbd//5+Of/6+Sb//Txz//+/v7//v7+//7+/v/+/v7/+fjn/+DVYv/l23n/5Npy//Dqsv/x7Ln/"
            "5dp0/+/prf/i1WH/5dlx//Dqsv/o5Jv/5Npy//Huwv/6+ev/3dZk/+fegv/s5qP/5dpz//Dtvv/w7b7/5dpz/9zQTP/s5Jn/9PLQ/+Xbdv/m34j//Pz4//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+/+nfif/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//7+/v/+/v7/6+KU//DtvP/8/Pj//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/8/fv//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//z79P/x7Lr/3OSc/9Dkmv/Q5Jr/0OSa/83ln//H5aD/wOeo/8Dpr//A6a//wOmv/7npsP+y6bD/sumw/7LpsP+t7Lv/rey7/63su/+n7Lz/nuy9/57u"
            "xP+e7sT/oO7E/7/02v/0/Pf//v7+//7+/v/+/v7//v7+//7+/v/5+On/1cw+/7zADv+0whX/p8Qe/57GJv+Xxyr/kcgu/4jJNf+Dyzv/ds1F/3HNSP9szkv/"
            "Y9BU/13RV/9Y0lv/U9Ri/0jVaP9i24D/sO7F/7Lvxv+y78b/su/G/63vyP+n78n/dOiu/03imf/j+ez//v7+//7+/v/+/v7//v7+/97VX//Kvwv/vMAO/7TC"
            "Ff+owxz/nsYm/5fHKv+RyC7/iMk1/4HLO/93zEL/cc1I/2zOS/9j0FT/XdFX/1jSW/9U02D/SdVp/0jVav/L9Nn//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "p/DK/2nmp//+/v7//v7+//7+/v/+/v7/y8ER/8m+CP/LzD3/5+OX/97kmv+tzkX/l8cq/5HIMf+t2XD/1uu0/7Xln/+75aL/fNNf/2fRWv+b4pb/xe/I/5jl"
            "o/9L1mv/SNVn/5fnq//+/v7//v7+/+r68f+88tT//v7+//7+/v/3/Pb/TOGV//7+/v/+/v7//v7+//7+/v/JvgX/08ky//r56//c5qT/3Oms//n56f+kzkf/"
            "uNx9//H67v/A56b/4PHO//7+/v+N23z/uuir/+n45/+w6K7/3/fn/7btv/9I1Wf/iuan//7+/v/+/v7/vPLU/1Tgkf/+/v7//v7+//7+/v9I4Zb//v7+//7+"
            "/v/+/v7//v7+/8m+Bf/n4Iv/6emw/7TCFf+owxz/5u/H/8jgjf/m8s//tt2D/4HKOv99z0z/8fry/5Ddhv/v+vD/e9t9/1jSW/9y2nr/9Pv0/1PYcv+K5qf/"
            "6vrx/8bz1f+a67v/St6M/8bz1f/O9dz//v7+/0jhlv/+/v7//v7+//7+/v/+/v7/yb4F/+Tdf//u7Ln/tMIV/6vEIf/t8s//0OSa/9/vxv++45j/gcs7/4nT"
            "XP/y+u//iNl3//P79P+T347/WNJb/4Ldhf/w+u//U9hy/4rmp/+78dD/VOCR/0ndiP822nv/TN+Q/2Djnv/4/Pj/SOGW//7+/v/+/v7//v7+//7+/v/JvgX/"
            "0MUg//H12v/v89P/7/PT//7+/v/Q5Jr/sNRe//f57P/e8dD/8fjn/8vtvv9w017/8/v0//T79P/W89b/8/vy/5/orv9I1Wf/iuan//7+/v/+/v7/wfLV/1Tg"
            "kf/+/v7//v7+//7+/v9I4Zb//v7+//7+/v/+/v7//v7+/8m+Bf/Jvgj/wsMd/83Xav/C2G7/3u7A/9Dkmv+RyC7/m9FU/7HhkP+a23r/b85L/2/SXP/z+/T/"
            "kuCP/5bjm/+B3of/S9Rm/0jVZ/+K5qf//v7+//7+/v/J9Nz/auOd//7+/v/+/v7//v7+/0jhlv/+/v7//v7+//7+/v/+/v7/zcIV/8q/C/+8wA7/tMIV/6rD"
            "G//X67f/0OSa/5HILv+IyTX/gcs7/3bNRf9xzUj/b9Jc//P79P922HD/WNJb/1PUYv9J1Wn/SNVn/5/ps//+/v7//v7+//z9+//3/Pb//v7+//7+/v/x+/T/"
            "Q+CS//7+/v/+/v7//v7+//7+/v/f2W//yr8L/7zADv+0whX/qMMc/7nUXP+k0FD/kcgx/4jJNf+Dyzv/ds1F/3HNSP9szkz/ouKY/2HSXv9Y0lv/U9Ri/0nV"
            "af9Q127/3Pfl//7+/v/+/v7//v7+//7+/v/+/v7/+/37/43ru/9+6bH//v7+//7+/v/+/v7//v7+//v68f/a1mX/v8IW/7TCFf+nxB7/nsYm/5fHKv+RyC7/"
            "iMk1/4PLO/92zUX/cc1I/2zOS/9j0FT/XdFX/1jSW/9T1GL/SNVo/1rafP+Q56z/kOes/5LosP+O6rX/iOq2/4Tptf9e45//ZeWl/+r68f/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/39t//5+is/83eg/+201v/oMs6/5HIMf+IyTX/jNBR/5/eh/++56j/zu7C/9Xwyv/V8Mr/1fDK/8bz1f/G89X/xvPV/8bz1f/G89X/"
            "xvPV/8bz1f/G89X/xvPV/9f35v/7/fv//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/7+/L/5vPW/8zorP+z3YH/idRj/3jR"
            "VP990lv/kNp7/6jlo//O8c//7fnr//z9+//+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/8/fv/7/rw/97x0P+56K7/jt6J/2zXbf9U12z/YtuA/4bkn/+z78j/1fbg//H79P/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "+/37/+n46v/O8c//nemx/3PhlP9F3IP/RdyD/2bimf+P6rj/u/LS/+X57P/+/v7//v7+//7+/v/+/v7//v7+f/7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//f89v/X9+b/tvHP/4Hnq/9P4JL/ROCS//X8+P/+/v7/"
            "/v7+//7+/n/+/v4//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+P////wD+/v6//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/r////8A////AP//"
            "/z/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7/"
            "/v7+//7+/v/+/v7//v7+//7+/v/+/v7/////P////wD///8A////AP///z/+/v6//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+"
            "/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+v////z////8A////AP///wD///8A////AP///wD+/v4/"
            "/v7+f/7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+//7+/v/+/v7//v7+f/7+"
            "/j////8A////AP///wD///8AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"
            "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="
        );
        sendResponse(socket, 200, "OK", "image/x-icon", ("HEAD" == method) ? QByteArray() : ico);
        return;
    }

    if (("GET" == method || "HEAD" == method) && "/manifest.webmanifest" == p)
    {
        static const QByteArray manifest = QByteArrayLiteral(R"JSON({"name":"IPdio DAB Tuner","short_name":"IPdio DAB Tuner","start_url":"/","display":"standalone","background_color":"#111111","theme_color":"#111111","icons":[{"src":"/apple-touch-icon.png?v=2","sizes":"180x180","type":"image/png"}]})JSON");
        sendResponse(socket, 200, "OK", "application/manifest+json; charset=utf-8", ("HEAD" == method) ? QByteArray() : manifest);
        return;
    }


    if ("POST" == method && "/api/tune" == p)
    {
        QJsonParseError perr;
        QJsonDocument doc = QJsonDocument::fromJson(body, &perr);
        if (QJsonParseError::NoError != perr.error || !doc.isObject())
        {
            sendError(socket, 400, "Bad Request", "Invalid JSON body");
            return;
        }
        QJsonObject o = doc.object();
        QString err;
        bool ok;
        if (o.contains("channel"))
        {
            ok = m_app->requestTuneChannel(o.value("channel").toString(), &err);
        }
        else if (o.contains("frequencyKHz"))
        {
            ok = m_app->requestTuneFrequency(uint32_t(o.value("frequencyKHz").toDouble()), &err);
        }
        else
        {
            sendError(socket, 400, "Bad Request", "Expected 'channel' or 'frequencyKHz'");
            return;
        }
        if (!ok)
        {
            sendError(socket, 409, "Conflict", err);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("POST" == method && "/api/service" == p)
    {
        QJsonParseError perr;
        QJsonDocument doc = QJsonDocument::fromJson(body, &perr);
        if (QJsonParseError::NoError != perr.error || !doc.isObject())
        {
            sendError(socket, 400, "Bad Request", "Invalid JSON body");
            return;
        }
        QJsonObject o = doc.object();
        uint32_t sid = 0;
        if (o.value("sid").isString())
        {
            sid = o.value("sid").toString().toUInt(nullptr, 0);  // accepts "0x..." or decimal
        }
        else
        {
            sid = uint32_t(o.value("sid").toDouble());
        }
        uint8_t scids = uint8_t(o.value("scids").toInt(0));

        QString err;
        if (!m_app->requestService(sid, scids, &err))
        {
            sendError(socket, 409, "Conflict", err);
            return;
        }
        QJsonObject res;
        res["ok"] = true;
        sendJson(socket, QJsonDocument(res));
        return;
    }

    if ("GET" == method && "/stream/audio" == p)
    {
        const bool icyRequested = ("1" == headers.value("icy-metadata"));
        startStreamClient(socket, icyRequested);
        return;
    }

    if ("GET" == method && "/api/slideshow" == p)
    {
        QByteArray data;
        QString contentType;
        if (!m_app->currentSlide(&data, &contentType))
        {
            sendError(socket, 404, "Not Found", "No slide available yet");
            return;
        }
        sendResponse(socket, 200, "OK", contentType.toLatin1(), data);
        return;
    }

    sendError(socket, 404, "Not Found", "Unknown endpoint: " + path);
}

void WebServer::sendResponse(QTcpSocket *socket, int status, const QString &statusText, const QByteArray &contentType, const QByteArray &body,
                              bool closeAfter)
{
    QByteArray header;
    header += "HTTP/1.1 " + QByteArray::number(status) + " " + statusText.toLatin1() + "\r\n";
    header += "Content-Type: " + contentType + "\r\n";
    header += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    header += "Access-Control-Allow-Origin: *\r\n";
    header += closeAfter ? "Connection: close\r\n" : "Connection: keep-alive\r\n";
    header += "\r\n";

    socket->write(header);
    socket->write(body);
    if (closeAfter)
    {
        socket->disconnectFromHost();
    }
}

void WebServer::sendJson(QTcpSocket *socket, const QJsonDocument &doc, int status)
{
    sendResponse(socket, status, status == 200 ? "OK" : "Error", "application/json", doc.toJson(QJsonDocument::Compact));
}

void WebServer::sendError(QTcpSocket *socket, int status, const QString &statusText, const QString &message)
{
    QJsonObject o;
    o["error"] = message;
    sendJson(socket, QJsonDocument(o), status);
}

void WebServer::startStreamClient(QTcpSocket *socket, bool icyMetadataRequested)
{
    int sampleRate = 48000;
    int numChannels = 2;
    m_app->currentAudioFormat(&sampleRate, &numChannels);

    QByteArray header;
    header += "HTTP/1.1 200 OK\r\n";
#if HAVE_MP3LAME
    // Real MP3 elementary stream, so it can be played back with a standard <audio> element
    // (and by any Icecast/SHOUTcast-aware client) instead of being manually decoded in JS.
    header += "Content-Type: audio/mpeg\r\n";
#else
    // Raw interleaved 16-bit LE PCM, not wrapped in a WAV container: browsers don't reliably
    // play an <audio> WAV stream of unknown/unbounded length, so the client instead reads this
    // via fetch()+ReadableStream and plays it through the Web Audio API.
    header += "Content-Type: application/octet-stream\r\n";
    header += "X-Audio-Sample-Rate: " + QByteArray::number(sampleRate) + "\r\n";
    header += "X-Audio-Channels: " + QByteArray::number(numChannels) + "\r\n";
#endif
    header += "Cache-Control: no-cache, no-store\r\n";
    header += "Access-Control-Allow-Origin: *\r\n";
    header += "icy-name: AbracaDABra-cli\r\n";

    ClientState &state = m_clients[socket];
    state.isStreamClient = true;
    // ICY (SHOUTcast/Icecast-style) inline metadata, so external players (VLC, foobar2000, ...)
    // can show the current DLS/DL Plus title/artist, similar to an Icecast source stream.
    if (icyMetadataRequested)
    {
        state.icyMetadata = true;
        state.icyMetaInt = 16000;
        state.bytesSinceMeta = 0;
        header += "icy-metaint: " + QByteArray::number(state.icyMetaInt) + "\r\n";
    }
    header += "Connection: close\r\n";
    header += "\r\n";
    socket->write(header);

    m_streamIdleTimer->stop();
    m_streamClients.insert(socket);
    qCInfo(webServer) << "Audio stream client connected, format" << sampleRate << "Hz" << numChannels << "ch, icy metadata"
                       << icyMetadataRequested;
}

QByteArray WebServer::buildIcyMetaBlock(ClientState &state)
{
    const QString title = m_app->currentStreamTitle();
    if (title == state.lastIcyTitle)
    {
        return QByteArray(1, char(0));  // unchanged since last interval -> zero-length block
    }
    state.lastIcyTitle = title;

    QString escaped = title;
    escaped.replace('\'', QStringLiteral("\\'"));
    QByteArray text = "StreamTitle='" + escaped.toUtf8() + "';";

    int numBlocks = std::min<int>((text.size() + 15) / 16, 255);
    QByteArray padded = text.leftJustified(numBlocks * 16, '\0', true);

    QByteArray out;
    out.append(char(numBlocks));
    out.append(padded);
    return out;
}

void WebServer::writeStreamData(QTcpSocket *socket, ClientState &state, const QByteArray &pcm)
{
    if (!state.icyMetadata)
    {
        socket->write(pcm);
        return;
    }

    int offset = 0;
    while (offset < pcm.size())
    {
        int chunkLen = std::min<int>(state.icyMetaInt - state.bytesSinceMeta, pcm.size() - offset);
        socket->write(pcm.constData() + offset, chunkLen);
        offset += chunkLen;
        state.bytesSinceMeta += chunkLen;
        if (state.bytesSinceMeta >= state.icyMetaInt)
        {
            socket->write(buildIcyMetaBlock(state));
            state.bytesSinceMeta = 0;
        }
    }
}

void WebServer::onAudioChunk(const QByteArray &pcm, int sampleRate, int numChannels)
{
    if (m_streamClients.isEmpty())
    {
        return;
    }

#if HAVE_MP3LAME
    if (!m_mp3Encoder.init(sampleRate, numChannels))
    {
        qCCritical(webServer) << "Failed to initialize MP3 encoder for" << sampleRate << "Hz" << numChannels << "ch";
        return;
    }
    const QByteArray data = m_mp3Encoder.encode(pcm);
    if (data.isEmpty())
    {
        return;  // LAME is still buffering internally; nothing to send yet
    }
#else
    const QByteArray &data = pcm;
#endif

    QList<QTcpSocket *> toRemove;
    for (QTcpSocket *socket : std::as_const(m_streamClients))
    {
        auto it = m_clients.find(socket);
        if (QAbstractSocket::ConnectedState != socket->state() || it == m_clients.end())
        {
            toRemove.append(socket);
            continue;
        }
        writeStreamData(socket, it.value(), data);
    }
    for (QTcpSocket *socket : std::as_const(toRemove))
    {
        m_streamClients.remove(socket);
    }
}

void WebServer::onStreamIdleTimeout()
{
    if (m_streamClients.isEmpty() && m_app->isStreamDecoupled())
    {
        m_app->requestStreamStop();
    }
}

QString WebServer::indexHtml()
{
    QString html = QStringLiteral(R"HTML(<!DOCTYPE html>
<html lang="de">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black">
<meta name="apple-mobile-web-app-title" content="IPdio DAB Tuner">
<meta name="application-name" content="IPdio DAB Tuner">
<meta name="theme-color" content="#111111">
<link rel="shortcut icon" href="/favicon.ico?v=2">
<link rel="icon" type="image/x-icon" href="/favicon.ico?v=2">
<link rel="icon" type="image/png" sizes="64x64" href="/favicon.png?v=2">
<link rel="apple-touch-icon" href="/apple-touch-icon.png?v=2">
<link rel="apple-touch-icon" sizes="180x180" href="/apple-touch-icon.png?v=2">
<link rel="manifest" href="/manifest.webmanifest?v=2">
<title>AbracaDABra &mdash; dnt IPdio mini Web-UI</title>
<style>
  :root { color-scheme: dark; }
  * { box-sizing: border-box; }
  body { font-family: system-ui, sans-serif; background:#111; color:#eee; margin:0; padding:1.25rem; }
  h1 { font-size:1.25rem; margin:0 0 1rem 0; display:flex; align-items:center; justify-content:space-between; flex-wrap:wrap; gap:.5rem; }
  .badge { font-size:.75rem; font-weight:600; color:#86efac; background:#14532d66; border:1px solid #166534; padding:.2rem .55rem; border-radius:999px; }
  .layout { display:flex; flex-direction:column; gap:1rem; max-width:1440px; margin:0 auto; }
  .infoGroup { order:1; display:flex; flex-direction:column; gap:1rem; }
  .sideList { order:2; display:flex; flex-direction:column; }
  .ensembleCard { order:3; }
  @media (min-width: 960px) {
    .layout {
      display:grid;
      grid-template-columns: minmax(320px, 390px) minmax(0, 1fr);
      gap:1rem;
      align-items:start;
    }
    .sideList {
      order:0;
      grid-column:1;
      grid-row:1 / span 2;
      position:sticky;
      top:1rem;
      max-height:calc(100vh - 4.5rem);
    }
    .infoGroup { order:0; grid-column:2; grid-row:1; }
    .ensembleCard { order:0; grid-column:2; grid-row:2; }
  }
  .card { background:#1b1b1b; border:1px solid #333; border-radius:8px; padding:1rem; }
  .cardHead { display:flex; align-items:center; justify-content:space-between; gap:.5rem; margin-bottom:.65rem; }
  .cardHead h2 { font-size:1rem; margin:0; }
  .grid { display:grid; grid-template-columns: repeat(auto-fit, minmax(150px,1fr)); gap:.75rem; }
  .statusGrid { grid-template-columns: repeat(auto-fit, minmax(110px,1fr)); }
  .stat.wide { grid-column: 1 / -1; }
  .statSplit { grid-column: 1 / -1; display:flex; flex-wrap:wrap; gap:.75rem; align-items:flex-start; }
  .statSender { flex: 0 1 180px; min-width:140px; }
  .statCodec { flex: 0 1 120px; min-width:95px; }
  .statTime { flex: 0 1 160px; min-width:130px; }
  .statTitle { flex: 1 1 220px; min-width:180px; }
  .stat label { display:block; font-size:.72rem; color:#999; text-transform:uppercase; letter-spacing:.05em; }
  .stat span { font-size:1.05rem; word-break:break-word; }
  table { width:100%; border-collapse: collapse; }
  th, td { text-align:left; padding:.45rem .5rem; border-bottom:1px solid #333; font-size:.9rem; }
  button, select, input[type="search"] { background:#2a2a2a; color:#eee; border:1px solid #444; border-radius:6px; padding:.4rem .7rem; font-size:.88rem; }
  button, select { cursor:pointer; }
  button:hover { background:#3a3a3a; }
  button:disabled { opacity:.55; cursor:default; }
  button.tuned { background:#1d4ed8; border-color:#2563eb; color:#fff; }
  button.playing { background:#2e7d32; border-color:#2e7d32; color:#fff; }
  button.btnSm { padding:.28rem .55rem; font-size:.8rem; }
  .btnGroup { display:inline-flex; gap:.35rem; align-items:center; flex-shrink:0; }
  #player { width:100%; margin-top:.5rem; }
  .row { display:flex; gap:.5rem; align-items:center; flex-wrap:wrap; }
  .statusRow { display:flex; gap:1rem; align-items:flex-start; flex-wrap:wrap; }
  #slide { width:auto; height:160px; max-width:min(100%, 240px); object-fit:contain; border-radius:6px; background:#141414; border:1px solid #333; display:none; flex-shrink:0; }
  #slide.visible { display:block; }
  #streamSlide { width:auto; height:120px; max-width:min(100%, 180px); object-fit:contain; border-radius:6px; background:#141414; border:1px solid #333; display:none; flex-shrink:0; }
  details.card summary { cursor:pointer; font-weight:600; }
  details.card[open] summary { margin-bottom:.75rem; }
  .muted { color:#9ca3af; font-size:.82rem; }
  #stationFilter { width:100%; margin-bottom:.6rem; }
  .stationScroll { overflow-y:auto; flex:1; min-height:140px; max-height:60vh; padding-right:.2rem; }
  @media (min-width: 960px) {
    .stationScroll { max-height:none; }
  }
  .stRow { display:flex; align-items:center; justify-content:space-between; gap:.5rem; padding:.45rem .5rem; border-bottom:1px solid #2a2a2a; border-radius:6px; }
  .stRow.active { background:#1e293b88; border-color:#334155; }
  .stMeta { display:flex; align-items:center; gap:.45rem; min-width:0; flex:1; }
  .stName { font-size:.88rem; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .chBadge { font-family:monospace; font-size:.72rem; color:#93c5fd; background:#1e3a8a55; border:1px solid #1e40af; border-radius:4px; padding:.1rem .35rem; flex-shrink:0; }
  .advSubBar { display:flex; align-items:center; justify-content:space-between; flex-wrap:wrap; gap:.5rem; margin-top:.85rem; padding-top:.75rem; border-top:1px solid #2a2a2a; }
  .cuWrap { margin-top:.85rem; padding-top:.75rem; border-top:1px solid #2a2a2a; }
  .cuHead { display:flex; align-items:center; justify-content:space-between; flex-wrap:wrap; gap:.4rem; margin-bottom:.45rem; font-size:.85rem; }
  .cuBar { position:relative; height:24px; background:#262626; border:1px solid #383838; border-radius:6px; overflow:hidden; }
  .cuSeg { position:absolute; top:0; bottom:0; border-right:1px solid #111; transition:filter .15s; cursor:pointer; }
  .cuSeg:hover { filter:brightness(1.2); }
  .cuSeg.active { box-shadow:inset 0 0 0 2px #fff; z-index:2; }
  .cuLegend { display:flex; flex-wrap:wrap; gap:.35rem; margin-top:.55rem; }
  .cuChip { display:inline-flex; align-items:center; gap:.35rem; font-size:.75rem; background:#242424; border:1px solid #333; border-radius:5px; padding:.18rem .45rem; }
  .cuChip.active { border-color:#60a5fa; background:#1e293b; color:#fff; }
  .cuDot { width:9px; height:9px; border-radius:2px; flex-shrink:0; }
  .layout.epgOpen .epgHide { display:none !important; }
  #epgCard { display:none; flex-direction:column; gap:.75rem; min-width:0; }
  .layout.epgOpen #epgCard { display:flex; }
  .epgHead { display:flex; align-items:center; justify-content:space-between; flex-wrap:wrap; gap:.5rem; }
  .epgDayBadge { font-size:.82rem; font-weight:600; color:#93c5fd; background:#1e3a8a55; border:1px solid #1e40af; padding:.22rem .6rem; border-radius:999px; }
  #epgScroll { position:relative; overflow:auto; border:1px solid #2e2e2e; border-radius:6px; background:#151515; max-height:68vh; cursor:grab; user-select:none; }
  #epgScroll.dragging { cursor:grabbing; }
  .epgGrid { position:relative; width:max-content; min-width:100%; }
  .epgHeaderRow { position:sticky; top:0; z-index:6; display:flex; background:#1e1e1e; border-bottom:1px solid #333; }
  .epgCorner { position:sticky; left:0; z-index:8; width:155px; min-width:155px; padding:.45rem .55rem; background:#1e1e1e; border-right:1px solid #333; font-size:.78rem; font-weight:600; color:#9ca3af; }
  .epgRuler { position:relative; width:8640px; height:32px; flex-shrink:0; }
  .epgTick { position:absolute; top:0; bottom:0; border-left:1px solid #2f2f2f; padding:6px 0 0 5px; font-size:.74rem; color:#9ca3af; white-space:nowrap; }
  .epgTick.midnight { border-left:2px solid #60a5fa; color:#93c5fd; font-weight:600; }
  .epgNowDot { position:absolute; top:0; bottom:0; width:2px; background:#ef4444; z-index:2; pointer-events:none; }
  .epgRow { display:flex; border-bottom:1px solid #242424; }
  .epgRow.epgCurRow { background:#17255444; }
  .epgSvc { position:sticky; left:0; z-index:4; width:155px; min-width:155px; padding:.5rem .55rem; background:#1a1a1a; border-right:1px solid #333; font-size:.84rem; font-weight:500; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; display:flex; align-items:center; }
  .epgRow.epgCurRow .epgSvc { background:#172554; color:#bfdbfe; font-weight:700; border-right-color:#2563eb; }
  .epgTrack { position:relative; width:8640px; height:48px; flex-shrink:0; }
  .epgProg { position:absolute; top:5px; bottom:5px; background:#262626; border:1px solid #3a3a3a; border-radius:5px; padding:3px 6px; overflow:hidden; cursor:pointer; display:flex; flex-direction:column; justify-content:center; }
  .epgProg:hover { background:#323232; border-color:#525252; }
  .epgProg.isNow { border-color:#2563eb; background:#1e3a8a55; }
  .epgRow.epgCurRow .epgProg.isNow { border-color:#22c55e; background:#14532d88; }
  .epgProg.selected { box-shadow:0 0 0 2px #93c5fd; }
  .epgProgTitle { font-size:.8rem; font-weight:600; white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }
  .epgProgTime { font-size:.69rem; color:#9ca3af; white-space:nowrap; }
  .epgNowLine { position:absolute; top:32px; bottom:0; width:2px; background:#ef4444; z-index:2; pointer-events:none; }
  #epgDetail { display:none; background:#161616; border:1px solid #333; border-radius:6px; padding:.7rem .85rem; font-size:.88rem; }
  #epgDetail.visible { display:block; }
  @media (max-width: 767px) {
    html { font-size:14px; }
    body { padding:.85rem; }
    .card { padding:.8rem; }
    h1 { font-size:1.12rem; }
    .stat span { font-size:.96rem; }
    #slide { height:110px; max-width:min(100%, 150px); }
    #streamSlide { height:88px; max-width:min(100%, 124px); }
  }
</style>
</head>
<body>
<h1>
  <span>AbracaDABra &mdash; dnt IPdio mini DAB/DAB+</span>
  <span class="badge">S/PDIF 100% + Web-UI</span>
</h1>

<div class="layout" id="mainLayout">
  <aside class="card sideList">
    <div class="cardHead">
      <h2>Senderliste <span id="stationCount" class="muted">(0)</span></h2>
      <button id="scanBtn" class="btnSm" onclick="toggleScan()">Suchlauf</button>
    </div>
    <div id="scanConfirmBox" style="display:none; background:#261b1b; border:1px solid #7f1d1d; border-radius:6px; padding:.55rem .65rem; margin-bottom:.5rem;">
      <div style="font-size:.84rem; color:#fecaca; margin-bottom:.45rem;">Aktuelle Senderliste wird gelöscht! Fortfahren?</div>
      <div class="row" style="justify-content:flex-end;">
        <button class="btnSm" onclick="cancelScanConfirm()">Abbrechen</button>
        <button class="btnSm" style="background:#991b1b; border-color:#dc2626; color:#fff;" onclick="confirmAndStartScan()">Suchlauf</button>
      </div>
    </div>
    <div id="scanInfo" class="muted" style="margin-bottom:.45rem; display:none;"></div>
    <input type="search" id="stationFilter" placeholder="Sender filtern..." oninput="renderStationList()">
    <div id="stationList" class="stationScroll">
      <div class="muted">Lade Senderliste...</div>
    </div>
  </aside>

  <div class="infoGroup">
    <div class="card">
      <div class="row">
        <select id="channelSelect"></select>
        <button onclick="tune()">Tune</button>
        <span id="tuneFeedback" class="muted"></span>
        <button id="epgToggleBtn" style="margin-left:auto; display:none;" onclick="toggleEpgView()">EPG</button>
      </div>
    </div>

    <div class="card statusRow epgHide">
      <img id="slide" alt="Station image">
      <div class="grid statusGrid" style="flex:1">
        <div class="stat"><label>Ensemble</label><span id="ensemble">-</span></div>
        <div class="stat"><label>Kanal</label><span id="channel">-</span></div>
        <div class="stat"><label>Frequenz</label><span id="freq">-</span></div>
        <div class="stat"><label>Sync</label><span id="sync">-</span></div>
        <div class="stat"><label>SNR</label><span id="snr">-</span></div>
        <div class="stat wide statSplit">
          <div class="stat statSender"><label>Sender</label><span id="nowplaying">-</span></div>
          <div class="stat statCodec"><label>Audio-Codec</label><span id="audioCodec">-</span></div>
          <div class="stat statTime"><label>DAB-Zeit</label><span id="dabTime">-</span></div>
          <div class="stat statTitle"><label>Titel (DL+)</label><span id="title">-</span></div>
        </div>
        <div class="stat wide"><label>Radiotext (DLS)</label><span id="dlsText">-</span></div>
        <div class="stat wide"><label>DL Plus info</label><span id="dlPlusTags">-</span></div>
      </div>
    </div>

    <div id="streamCard" class="card statusRow epgHide" style="display:none; border-color:#2e7d32;">
      <img id="streamSlide" alt="Stream cover">
      <div class="grid" style="flex:1">
        <div class="stat wide" style="display:flex; align-items:center; justify-content:space-between; gap:.5rem; flex-wrap:wrap;">
          <span class="badge">Webstream entkoppelt (S/PDIF bleibt unabhängig)</span>
          <button id="syncStreamBtn" class="btnSm" onclick="syncToStream()">Auf S/PDIF übernehmen</button>
        </div>
        <div class="stat wide statSplit">
          <div class="stat statSender"><label>Webstream Sender</label><span id="streamLabel">-</span></div>
          <div class="stat statCodec"><label>Audio-Codec</label><span id="streamAudioCodec">-</span></div>
          <div class="stat statTitle"><label>Webstream Titel (DL+)</label><span id="streamTitle">-</span></div>
        </div>
        <div class="stat wide"><label>Webstream Radiotext (DLS)</label><span id="streamDls">-</span></div>
      </div>
    </div>

    <details class="card epgHide">
      <summary>Technische Informationen</summary>
      <div class="grid">
        <div class="stat"><label>Ensemble ID</label><span id="advEid">-</span></div>
        <div class="stat"><label>Service ID (SID)</label><span id="advSid">-</span></div>
        <div class="stat"><label>TII Code</label><span id="advTii">-</span></div>
        <div class="stat"><label>Standort (TII DB)</label><span id="advTx">-</span></div>
        <div class="stat"><label>Freq. offset</label><span id="freqOffset">-</span></div>
        <div class="stat"><label>Sub-ch / Schutz</label><span id="advBitRate">-</span></div>
        <div class="stat"><label>FIB errors</label><span id="fibErrors">-</span></div>
        <div class="stat"><label>MSC CRC errors</label><span id="mscCrcErrors">-</span></div>
        <div class="stat"><label>RS bit errors</label><span id="rsBitErrors">-</span></div>
        <div class="stat"><label>RS uncorrectable</label><span id="rsUncorrectable">-</span></div>
      </div>
      <div class="advSubBar">
        <div>
          <div id="tiiMulti" class="muted">TII-Empfang: -</div>
          <div id="tiiDbInfo" class="muted">TII-Datenbank: -</div>
          <div id="tiiTermsHint" class="muted" style="display:none; margin-top:.2rem;">Datenquelle: <a href="https://www.fmlist.org/fmlist_copyright_disclaimer_legal_notice.php" target="_blank" rel="noopener noreferrer" style="color:#93c5fd;">FMLIST Nutzungsbedingungen</a> (nur für private, nicht-kommerzielle Nutzung)</div>
        </div>
        <button id="tiiUpdateBtn" class="btnSm" onclick="updateTiiDb()">TII-DB laden</button>
      </div>
      <div id="tiiConfirmBox" style="display:none; background:#172033; border:1px solid #1e40af; border-radius:6px; padding:.65rem .75rem; margin-top:.6rem;">
        <div style="font-size:.84rem; color:#dbeafe; line-height:1.45; margin-bottom:.5rem;">
          Die TII-Senderdatenbank wird von <strong>FMLIST</strong> (UKW/TV-Arbeitskreis e.V.) bereitgestellt. Die Daten dürfen ausschließlich für den <strong>privaten, nicht-kommerziellen Gebrauch</strong> verwendet werden. Mit dem Download bestätigst du die <a href="https://www.fmlist.org/fmlist_copyright_disclaimer_legal_notice.php" target="_blank" rel="noopener noreferrer" style="color:#93c5fd; text-decoration:underline;">FMLIST Nutzungsbedingungen</a>.
        </div>
        <div class="row" style="justify-content:flex-end;">
          <button class="btnSm" onclick="cancelTiiConfirm()">Abbrechen</button>
          <button class="btnSm" style="background:#1d4ed8; border-color:#2563eb; color:#fff;" onclick="confirmAndStartTiiUpdate()">Akzeptieren &amp; TII-DB laden</button>
        </div>
      </div>
      <div class="cuWrap">
        <div class="cuHead">
          <strong>Ensemble-Zusammenstellung</strong>
          <span id="cuSummary" class="muted">0 / 864 CU</span>
        </div>
        <div id="cuBar" class="cuBar"></div>
        <div id="cuLegend" class="cuLegend"></div>
      </div>
    </details>
    <div id="epgCard" class="card">
      <div class="epgHead">
        <div class="row">
          <strong style="font-size:1rem;">Programmführer (EPG)</strong>
          <span id="epgDayBadge" class="epgDayBadge">Heute</span>
        </div>
        <div class="btnGroup">
          <button class="btnSm" onclick="scrollEpgTo('today')">Heute</button>
          <button class="btnSm" onclick="scrollEpgTo('now')">Jetzt</button>
          <button class="btnSm" onclick="scrollEpgTo('tomorrow')">Morgen</button>
          <button class="btnSm" onclick="toggleEpgView(false)">Schließen</button>
        </div>
      </div>
      <div id="epgScroll"></div>
      <div id="epgDetail"></div>
    </div>
  </div>

  <div class="card ensembleCard epgHide">
    <div class="cardHead">
      <h2>Aktuelles Ensemble</h2>
      <span id="ensembleBadge" class="muted"></span>
    </div>
    <table>
      <thead><tr><th>Service</th><th>Sub-ch</th><th>Bitrate</th><th>Aktion</th></tr></thead>
      <tbody id="services"></tbody>
    </table>
    <div class="row" style="margin-top:.75rem;">
      <span id="playerStatus">Not playing</span>
      <button onclick="stopPlayback()">Stop</button>
      <label for="volume">Volume</label>
      <input type="range" id="volume" min="0" max="100" value="100" oninput="setVolume(this.value)">
    </div>
    <audio id="player" style="display:none"></audio>
  </div>
</div>

<script>
let lastSlideVersion = 0;
let lastStreamSlideVersion = 0;
let lastStatus = null;
let scannedStations = [];
let scannedLoaded = false;
let scanning = false;
let scanAbort = false;
let tuneSeq = 0;
let browserPlayingKey = '';
let browserStreaming = false;
let lastListRefresh = 0;
let lastStationSig = '';
let lastServicesSig = '';
let uiPointerDown = false;
document.addEventListener('pointerdown', (e) => {
  if (e.target && e.target.closest && e.target.closest('#stationList, #services')) uiPointerDown = true;
}, true);
document.addEventListener('pointerup', () => { uiPointerDown = false; }, true);
let stationListUserScrolled = false;
document.addEventListener('pointercancel', () => { uiPointerDown = false; }, true);
(function initStationScrollGuard(){
  const box = document.getElementById('stationList');
  if (!box) return;
  const markScrolled = () => { stationListUserScrolled = true; };
  box.addEventListener('wheel', markScrolled, { passive: true, once: true });
  box.addEventListener('touchmove', markScrolled, { passive: true, once: true });
  box.addEventListener('pointerdown', markScrolled, { passive: true, once: true });
})();
function centerActiveStationOnce(){
  if (window.__ipdioStationCentered || stationListUserScrolled) return;
  const flt = document.getElementById('stationFilter');
  if (flt && flt.value && flt.value.trim()) return;
  const box = document.getElementById('stationList');
  if (!box) return;
  const activeRow = box.querySelector('.stRow.active');
  if (!activeRow) return;
  window.__ipdioStationCentered = true;
  requestAnimationFrame(() => {
    if (stationListUserScrolled) return;
    const boxRect = box.getBoundingClientRect();
    const rowRect = activeRow.getBoundingClientRect();
    if (!boxRect.height || !rowRect.height) return;
    const relTop = (rowRect.top - boxRect.top) + box.scrollTop;
    const target = relTop - (box.clientHeight - rowRect.height) / 2;
    const maxScroll = Math.max(0, box.scrollHeight - box.clientHeight);
    box.scrollTop = Math.max(0, Math.min(maxScroll, target));
  });
}
const CU_PALETTE = ['#4285F4','#EA4335','#FBBC05','#34A853','#9C27B0','#FF9800','#00BCD4','#795548'];

function normSid(v){
  if (v === null || v === undefined || v === '') return '';
  const n = Number(v);
  if (!Number.isNaN(n) && n > 0) return '0x' + n.toString(16).toLowerCase();
  return String(v).trim().toLowerCase();
}

function svcKey(sid, scids){
  return normSid(sid) + ':' + Number(scids || 0);
}

function isServiceActive(sid, scids, ch, statusObj){
  const s = statusObj || lastStatus;
  if (!s || !s.current || !s.current.playing) return false;
  const curSid = normSid(s.current.sid);
  const tgtSid = normSid(sid);
  if (!curSid || curSid !== tgtSid) return false;
  if (Number(s.current.scids || 0) !== Number(scids || 0)) return false;
  if (ch && s.channel && String(s.channel).toUpperCase() !== String(ch).toUpperCase()) return false;
  return true;
}

function isStreamServiceActive(sid, scids, ch, statusObj){
  const s = statusObj || lastStatus;
  if (s && s.stream && s.stream.decoupled && s.stream.sid) {
    if (normSid(s.stream.sid) !== normSid(sid)) return false;
    if (Number(s.stream.scids || 0) !== Number(scids || 0)) return false;
    if (ch && s.channel && String(s.channel).toUpperCase() !== String(ch).toUpperCase()) return false;
    return true;
  }
  const hasCur = Boolean(s && s.current && s.current.playing && s.current.sid);
  if (hasCur) return isServiceActive(sid, scids, ch, s);
  return browserPlayingKey === svcKey(sid, scids);
}

async function ensureStatus(forceFresh = false){
  if (!forceFresh && lastStatus) return lastStatus;
  try {
    const r = await fetch('/api/status');
    lastStatus = await r.json();
  } catch (e) {}
  return lastStatus;
}

async function loadChannels(){
  const r = await fetch('/api/channels');
  const j = await r.json();
  const sel = document.getElementById('channelSelect');
  sel.innerHTML = '';
  (j.channels || []).forEach(c => {
    const opt = document.createElement('option');
    opt.value = c.channel;
    opt.textContent = c.channel + ' (' + (c.frequencyKHz/1000).toFixed(3) + ' MHz)';
    sel.appendChild(opt);
  });
}

async function tune(){
  const ch = document.getElementById('channelSelect').value;
  await fetch('/api/tune', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({channel: ch})});
  setTimeout(refresh, 400);
}

function cancelTiiConfirm(){
  const box = document.getElementById('tiiConfirmBox');
  if (box) box.style.display = 'none';
}

function updateTiiDb(){
  const db = (lastStatus && lastStatus.tiiDb) || {};
  if (!db.loaded) {
    const box = document.getElementById('tiiConfirmBox');
    if (box) {
      box.style.display = (box.style.display === 'none' || !box.style.display) ? 'block' : 'none';
      return;
    }
  }
  confirmAndStartTiiUpdate();
}

async function confirmAndStartTiiUpdate(){
  cancelTiiConfirm();
  const btn = document.getElementById('tiiUpdateBtn');
  const info = document.getElementById('tiiDbInfo');
  btn.disabled = true;
  info.textContent = 'TII-Datenbank: Download gestartet...';
  try {
    const r = await fetch('/api/tii/update', {method:'POST', headers:{'Content-Type':'application/json'}, body:'{}'});
    if (!r.ok) {
      const errTxt = await r.text();
      info.textContent = 'TII-Datenbank Fehler: ' + errTxt;
      btn.disabled = false;
    } else {
      setTimeout(refresh, 800);
    }
  } catch (e) {
    info.textContent = 'TII-Datenbank Download fehlgeschlagen.';
    btn.disabled = false;
  }
}

async function tuneOnly(sid, scids, ch){
  const mySeq = ++tuneSeq;
  const fb = document.getElementById('tuneFeedback');
  const tgtSid = normSid(sid);
  const tgtScids = Number(scids || 0);
  if (fb) fb.textContent = 'Stelle Sender ein...';
  const s = await ensureStatus(true);
  if (mySeq !== tuneSeq) return false;
  const curCh = (s && s.channel) ? String(s.channel).toUpperCase() : '';
  const wantCh = ch ? String(ch).toUpperCase() : '';

  if (wantCh && wantCh !== curCh) {
    if (fb) fb.textContent = 'Wechsle auf Kanal ' + ch + '...';
    await fetch('/api/tune', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({channel: ch})
    });
    for (let i = 0; i < 28; i++) {
      if (mySeq !== tuneSeq) return false;
      await new Promise(res => setTimeout(res, 300));
      try {
        const sr = await fetch('/api/status');
        const sj = await sr.json();
        lastStatus = sj;
        const sameCh = sj.channel && String(sj.channel).toUpperCase() === wantCh;
        const hasSvc = Array.isArray(sj.services) && sj.services.some(x => normSid(x.sid) === tgtSid);
        if (sameCh && hasSvc) break;
      } catch (e) {}
    }
  }

  if (mySeq !== tuneSeq) return false;
  if (fb) fb.textContent = 'Stelle Sender ein...';
  let ok = false;
  for (let attempt = 0; attempt < 5; attempt++) {
    if (mySeq !== tuneSeq) return false;
    try {
      const resp = await fetch('/api/service', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({sid: sid, scids: tgtScids})
      });
      if (resp.ok) {
        ok = true;
        break;
      }
    } catch (e) {}
    await new Promise(res => setTimeout(res, 500));
  }
  if (mySeq !== tuneSeq) return false;
  if (fb) {
    if (ok) {
      fb.textContent = '';
    } else {
      fb.textContent = 'Senderwechsel fehlgeschlagen – bitte erneut versuchen';
      setTimeout(() => { if (mySeq === tuneSeq && fb.textContent.startsWith('Senderwechsel')) fb.textContent = ''; }, 3500);
    }
  }
  await refresh();
  return ok;
}

async function tuneService(sid, scids, ch){
  await tuneOnly(sid, scids, ch);
}

async function loadStationList(){
  try {
    const r = await fetch('/api/stationlist');
    const j = await r.json();
    if (Array.isArray(j.stations)) {
      scannedStations = j.stations;
      scannedLoaded = true;
      renderStationList();
    }
  } catch (e) { console.error(e); }
}

async function syncToStream(){
  if (!lastStatus || !lastStatus.stream || !lastStatus.stream.decoupled || !lastStatus.stream.sid) return;
  await tuneOnly(lastStatus.stream.sid, lastStatus.stream.scids, lastStatus.channel || '');
}

function makeActionButtons(sid, scids, ch){
  const wrap = document.createElement('div');
  wrap.className = 'btnGroup';
  const active = isServiceActive(sid, scids, ch);
  const bPlaying = browserStreaming && isStreamServiceActive(sid, scids, ch);

  const btnTune = document.createElement('button');
  btnTune.className = 'btnSm btnTune' + (active ? ' tuned' : '');
  btnTune.textContent = 'Tune';
  btnTune.title = 'Lokal (S/PDIF) einstellen (im gleichen Ensemble bleibt Webstream unabhängig)';
  btnTune.onclick = () => tuneService(sid, scids, ch);

  const btnPlay = document.createElement('button');
  btnPlay.className = 'btnSm btnPlay' + (bPlaying ? ' playing' : '');
  btnPlay.textContent = bPlaying ? 'Playing' : 'Play';
  btnPlay.title = 'Im Browser abspielen (im gleichen Ensemble unabhängig von S/PDIF)';
  btnPlay.onclick = () => playService(sid, scids, ch);

  wrap.appendChild(btnTune);
  wrap.appendChild(btnPlay);
  return wrap;
}

function renderStationList(){
  const box = document.getElementById('stationList');
  const cnt = document.getElementById('stationCount');
  const q = (document.getElementById('stationFilter').value || '').trim().toLowerCase();
  cnt.textContent = '(' + scannedStations.length + ')';

  const filtered = scannedStations.filter(st => {
    if (!q) return true;
    const name = String(st.name || st.label || '').toLowerCase();
    const ch = String(st.channel || '').toLowerCase();
    return name.includes(q) || ch.includes(q);
  });

  if (!filtered.length) {
    const emptySig = 'EMPTY:' + (scannedStations.length > 0 ? '1' : '0') + ':' + (scanning ? '1' : '0');
    if (emptySig === lastStationSig && box.children.length > 0 && !box.querySelector('.stRow')) return;
    if (uiPointerDown) return;
    lastStationSig = emptySig;
    box.innerHTML = '';
    const msg = document.createElement('div');
    msg.className = 'muted';
    msg.textContent = scannedStations.length
      ? 'Keine Treffer fuer diesen Filter.'
      : (scanning
          ? 'Suchlauf läuft – Senderliste wird neu aufgebaut...'
          : 'Noch kein Suchlauf gespeichert. Klicke auf "Suchlauf" oder nutze am Frontpanel Reply -> Sendersuchlauf.');
    box.appendChild(msg);
    return;
  }

  const listSig = filtered.map(st => [st.sid || st.id, Number(st.scids || 0), st.channel || '', st.name || st.label || ''].join('|')).join(';');
  const curRows = box.querySelectorAll('.stRow');
  if (listSig === lastStationSig && curRows.length === filtered.length) {
    curRows.forEach(row => {
      const rSid = row.dataset.sid || '';
      const rScids = Number(row.dataset.scids || 0);
      const rCh = row.dataset.ch || '';
      const active = isServiceActive(rSid, rScids, rCh);
      const bPlaying = browserStreaming && isStreamServiceActive(rSid, rScids, rCh);
      row.classList.toggle('active', active);
      const bT = row.querySelector('.btnTune');
      if (bT) bT.classList.toggle('tuned', active);
      const bP = row.querySelector('.btnPlay');
      if (bP) {
        bP.classList.toggle('playing', bPlaying);
        bP.textContent = bPlaying ? 'Playing' : 'Play';
      }
    });
    centerActiveStationOnce();
    return;
  }
  if (uiPointerDown) return;
  lastStationSig = listSig;
  box.innerHTML = '';

  filtered.forEach(st => {
    const sid = st.sid || st.id;
    const scids = Number(st.scids || 0);
    const ch = st.channel || '';
    const active = isServiceActive(sid, scids, ch);

    const row = document.createElement('div');
    row.className = 'stRow' + (active ? ' active' : '');
    row.dataset.sid = String(sid);
    row.dataset.scids = String(scids);
    row.dataset.ch = String(ch);

    const meta = document.createElement('div');
    meta.className = 'stMeta';

    if (ch) {
      const badge = document.createElement('span');
      badge.className = 'chBadge';
      badge.textContent = ch;
      meta.appendChild(badge);
    }

    const nameEl = document.createElement('span');
    nameEl.className = 'stName';
    nameEl.textContent = st.name || st.label || sid;
    nameEl.title = (st.name || st.label || sid) + (ch ? ' (' + ch + ')' : '');
    meta.appendChild(nameEl);

    row.appendChild(meta);
    row.appendChild(makeActionButtons(sid, scids, ch));
    box.appendChild(row);
  });
  centerActiveStationOnce();
}

function renderServicesTable(s){
  const tbody = document.getElementById('services');
  const ch = (s && s.channel) ? s.channel : '';
  const eb = document.getElementById('ensembleBadge');
  if (eb) eb.textContent = ch ? ('Kanal ' + ch) : '';

  const svcs = (s && Array.isArray(s.services)) ? s.services : [];
  const svcSig = ch + '|' + svcs.map(svc => [svc.sid, Number(svc.scids || 0), svc.label || '', svc.subChId || 0, svc.bitRate || 0].join(',')).join(';');
  const curRows = tbody.querySelectorAll('tr');
  if (svcSig === lastServicesSig && curRows.length === svcs.length) {
    curRows.forEach(tr => {
      const rSid = tr.dataset.sid || '';
      const rScids = Number(tr.dataset.scids || 0);
      const active = isServiceActive(rSid, rScids, ch);
      const bPlaying = browserStreaming && isStreamServiceActive(rSid, rScids, ch);
      const bT = tr.querySelector('.btnTune');
      if (bT) bT.classList.toggle('tuned', active);
      const bP = tr.querySelector('.btnPlay');
      if (bP) {
        bP.classList.toggle('playing', bPlaying);
        bP.textContent = bPlaying ? 'Playing' : 'Play';
      }
    });
    return;
  }
  if (uiPointerDown) return;
  lastServicesSig = svcSig;
  tbody.innerHTML = '';

  svcs.forEach(svc => {
    const tr = document.createElement('tr');
    tr.dataset.sid = String(svc.sid);
    tr.dataset.scids = String(Number(svc.scids || 0));

    const tdLabel = document.createElement('td');
    tdLabel.textContent = svc.label;
    tr.appendChild(tdLabel);

    const tdSub = document.createElement('td');
    tdSub.textContent = svc.subChId;
    tr.appendChild(tdSub);

    const tdBr = document.createElement('td');
    tdBr.textContent = svc.bitRate + ' kbps';
    tr.appendChild(tdBr);

    const tdAct = document.createElement('td');
    tdAct.appendChild(makeActionButtons(svc.sid, svc.scids, ch));
    tr.appendChild(tdAct);

    tbody.appendChild(tr);
  });
}

function renderCuLayout(s){
  const bar = document.getElementById('cuBar');
  const leg = document.getElementById('cuLegend');
  const sum = document.getElementById('cuSummary');
  if (!bar || !leg || !sum) return;
  const subs = (s && Array.isArray(s.subchannels)) ? s.subchannels : [];
  bar.innerHTML = '';
  leg.innerHTML = '';
  let usedCu = 0;

  subs.forEach((sc, idx) => {
    const numCU = Number(sc.numCU || 0);
    const startCU = Number(sc.startCU || 0);
    usedCu += numCU;
    const color = CU_PALETTE[idx % CU_PALETTE.length];
    const lbl = (Array.isArray(sc.labels) && sc.labels.length) ? sc.labels.join(', ') : ('SubCh ' + sc.subChId);
    const tip = 'SubCh ' + sc.subChId + ': ' + lbl + ' | ' + numCU + ' CU [' + startCU + '..' + (startCU + Math.max(0, numCU - 1)) + '] | ' + (sc.bitRate ? (sc.bitRate + ' kbps ') : '') + (sc.codec || '') + (sc.protection ? (' (' + sc.protection + ')') : '');

    const seg = document.createElement('div');
    seg.className = 'cuSeg' + (sc.active ? ' active' : '');
    seg.style.left = ((startCU / 864) * 100).toFixed(2) + '%';
    seg.style.width = ((numCU / 864) * 100).toFixed(2) + '%';
    seg.style.background = color;
    seg.title = tip;
    bar.appendChild(seg);

    const chip = document.createElement('div');
    chip.className = 'cuChip' + (sc.active ? ' active' : '');
    chip.title = tip;
    const dot = document.createElement('span');
    dot.className = 'cuDot';
    dot.style.background = color;
    const txt = document.createElement('span');
    txt.textContent = lbl + ' (' + numCU + ' CU)';
    chip.appendChild(dot);
    chip.appendChild(txt);
    leg.appendChild(chip);
  });

  const freeCu = Math.max(0, 864 - usedCu);
  const pct = ((usedCu / 864) * 100).toFixed(1);
  sum.textContent = usedCu + ' / 864 CU (' + pct + '%) - ' + freeCu + ' CU frei';
}

function renderAllLists(){
  renderStationList();
  if (lastStatus) renderServicesTable(lastStatus);
}

function toggleScan(){
  if (scanning) {
    scanAbort = true;
    document.getElementById('scanBtn').disabled = true;
    return;
  }
  const cbox = document.getElementById('scanConfirmBox');
  if (cbox) {
    cbox.style.display = (cbox.style.display === 'none' || !cbox.style.display) ? 'block' : 'none';
  }
}

function cancelScanConfirm(){
  const cbox = document.getElementById('scanConfirmBox');
  if (cbox) cbox.style.display = 'none';
}

function confirmAndStartScan(){
  cancelScanConfirm();
  startScan();
}

async function startScan(){
  if (scanning) return;
  scanning = true;
  scanAbort = false;
  const btn = document.getElementById('scanBtn');
  const info = document.getElementById('scanInfo');
  btn.textContent = 'Abbrechen';
  info.style.display = 'block';
  info.textContent = 'Leere Senderliste und starte Band-III Suchlauf...';

  const prev = lastStatus;
  const prevCh = prev && prev.channel ? prev.channel : '';
  const prevSid = prev && prev.current && prev.current.playing ? prev.current.sid : '';
  const prevScids = prev && prev.current ? Number(prev.current.scids || 0) : 0;

  scannedStations = [];
  if (typeof lastStationSig !== 'undefined') lastStationSig = '';
  renderStationList();
  try {
    await fetch('/api/stationlist', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({stations: [], stations_scanned: false})
    });
  } catch (e) {}

  try {
    const chResp = await fetch('/api/channels');
    const chJson = await chResp.json();
    const channels = (chJson.channels || []).map(c => c.channel);
    const found = {};

    for (let i = 0; i < channels.length; i++) {
      if (scanAbort) break;
      const ch = channels[i];
      info.textContent = 'Suche Kanal ' + ch + ' (' + (i + 1) + '/' + channels.length + ') - ' + Object.keys(found).length + ' Sender';
      await fetch('/api/tune', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({channel: ch})
      });
      await new Promise(res => setTimeout(res, 1300));
      if (scanAbort) break;
      let stResp = await fetch('/api/status');
      let st = await stResp.json();
      if (Number(st.syncLevel || 0) > 0) {
        await new Promise(res => setTimeout(res, 1100));
        if (scanAbort) break;
        stResp = await fetch('/api/status');
        st = await stResp.json();
        (st.services || []).forEach(svc => {
          const sid = svc.sid;
          const scids = Number(svc.scids || 0);
          const label = String(svc.label || '').trim();
          if (sid && label) {
            const key = ch + ':' + normSid(sid) + ':' + scids;
            found[key] = {id: sid, sid: sid, scids: scids, name: label, channel: ch};
          }
        });
      }
    }

    const list = Object.values(found).sort((a, b) => a.name.toLowerCase().localeCompare(b.name.toLowerCase()));
    if (list.length > 0) {
      scannedStations = list;
      await fetch('/api/stationlist', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({stations: list, stations_scanned: true})
      });
      renderStationList();
      info.textContent = 'Suchlauf fertig: ' + list.length + ' Sender gespeichert.';
      const prevMatch = prevSid && prevCh && list.some(x => normSid(x.sid) === normSid(prevSid) && String(x.channel).toUpperCase() === String(prevCh).toUpperCase());
      if (prevMatch) {
        await tuneOnly(prevSid, prevScids, prevCh);
      } else {
        await tuneOnly(list[0].sid, list[0].scids, list[0].channel);
      }
    } else {
      scannedStations = [];
      if (typeof lastStationSig !== 'undefined') lastStationSig = '';
      await fetch('/api/stationlist', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({stations: [], stations_scanned: false})
      }).catch(() => {});
      renderStationList();
      info.textContent = scanAbort ? 'Suchlauf abgebrochen.' : 'Keine Sender gefunden.';
    }
  } catch (e) {
    console.error(e);
    info.textContent = 'Fehler beim Suchlauf.';
  } finally {
    scanning = false;
    scanAbort = false;
    btn.disabled = false;
    btn.textContent = 'Suchlauf';
    renderStationList();
  }
}
)HTML");

#if HAVE_MP3LAME
    html += QStringLiteral(R"HTML(
const player = document.getElementById('player');
let lastSid = null;
let lastScids = 0;
let lastCh = '';

if ('mediaSession' in navigator) {
  navigator.mediaSession.setActionHandler('play', () => { if (null !== lastSid) playService(lastSid, lastScids, lastCh); });
  navigator.mediaSession.setActionHandler('pause', () => stopPlayback(true));
  navigator.mediaSession.setActionHandler('stop', () => stopPlayback(true));
}

function setVolume(percent){
  player.volume = percent / 100;
}

function stopPlayback(notifyBackend = true){
  player.pause();
  player.removeAttribute('src');
  player.load();
  browserStreaming = false;
  browserPlayingKey = '';
  document.getElementById('playerStatus').textContent = 'Not playing';
  if ('mediaSession' in navigator) {
    navigator.mediaSession.playbackState = 'paused';
    navigator.mediaSession.setPositionState();
  }
  if (notifyBackend) {
    fetch('/api/stream/stop', {method:'POST'}).then(() => setTimeout(refresh, 150)).catch(() => {});
  }
  renderAllLists();
}

async function playService(sid, scids, ch){
  lastSid = sid;
  lastScids = Number(scids || 0);
  lastCh = ch || '';
  stopPlayback(false);

  const curStatus = await ensureStatus(true);
  const curCh = (curStatus && curStatus.channel) ? String(curStatus.channel).toUpperCase() : '';
  const wantCh = ch ? String(ch).toUpperCase() : '';
  const needMuxTune = !curStatus || !curStatus.current || !curStatus.current.playing || (wantCh && curCh && wantCh !== curCh);

  if (needMuxTune) {
    await tuneOnly(sid, scids, ch);
  } else {
    try {
      const sr = await fetch('/api/stream', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({sid: sid, scids: Number(scids || 0), channel: ch || ''})
      });
      if (!sr.ok) {
        await tuneOnly(sid, scids, ch);
      } else {
        const sj = await sr.json().catch(() => ({}));
        if (sj.decoupled) {
          await new Promise(res => setTimeout(res, 200));
        }
        await refresh();
      }
    } catch (e) {
      await tuneOnly(sid, scids, ch);
    }
  }

  browserStreaming = true;
  browserPlayingKey = svcKey(sid, scids);
  document.getElementById('playerStatus').textContent = 'Playing...';
  if ('mediaSession' in navigator) {
    navigator.mediaSession.playbackState = 'playing';
    try {
      navigator.mediaSession.setPositionState({duration: Infinity, playbackRate: 1, position: 0});
    } catch (e) {}
  }
  renderAllLists();
  player.src = '/stream/audio?_=' + Date.now();
  player.volume = document.getElementById('volume').value / 100;
  try {
    await player.play();
  } catch (e) {
    console.error(e);
    stopPlayback(true);
  }
}
player.onerror = () => stopPlayback(true);
)HTML");
#else
    html += QStringLiteral(R"HTML(
let audioCtx = null;
let gainNode = null;
let nextStartTime = 0;
let streamXhr = null;
let leftoverBytes = new Uint8Array(0);

if ('mediaSession' in navigator) {
  navigator.mediaSession.setActionHandler('pause', () => stopPlayback(true));
  navigator.mediaSession.setActionHandler('stop', () => stopPlayback(true));
}

function setVolume(percent){
  if (gainNode) {
    gainNode.gain.value = percent / 100;
  }
}

function stopPlayback(notifyBackend = true){
  if (streamXhr) {
    const x = streamXhr;
    streamXhr = null;
    x.abort();
  }
  leftoverBytes = new Uint8Array(0);
  browserStreaming = false;
  browserPlayingKey = '';
  document.getElementById('playerStatus').textContent = 'Not playing';
  if ('mediaSession' in navigator) {
    navigator.mediaSession.playbackState = 'paused';
  }
  if (notifyBackend) {
    fetch('/api/stream/stop', {method:'POST'}).then(() => setTimeout(refresh, 150)).catch(() => {});
  }
  renderAllLists();
}

function feedPcm(chunk, numChannels, sampleRate){
  let combined = chunk;
  if (leftoverBytes.length) {
    combined = new Uint8Array(leftoverBytes.length + chunk.length);
    combined.set(leftoverBytes, 0);
    combined.set(chunk, leftoverBytes.length);
  }
  const frameBytes = 2 * numChannels;
  const usableLen = combined.length - (combined.length % frameBytes);
  leftoverBytes = combined.slice(usableLen);
  if (0 === usableLen) {
    return;
  }

  const view = new DataView(combined.buffer, combined.byteOffset, usableLen);
  const numFrames = usableLen / frameBytes;
  const buffer = audioCtx.createBuffer(numChannels, numFrames, sampleRate);
  for (let ch = 0; ch < numChannels; ch++) {
    const channelData = buffer.getChannelData(ch);
    for (let i = 0; i < numFrames; i++) {
      channelData[i] = view.getInt16(i * frameBytes + ch * 2, true) / 32768;
    }
  }

  const src = audioCtx.createBufferSource();
  src.buffer = buffer;
  src.connect(gainNode);
  const now = audioCtx.currentTime;
  if (nextStartTime < now) {
    nextStartTime = now + 0.2;
  }
  src.start(nextStartTime);
  nextStartTime += buffer.duration;
}

async function playService(sid, scids, ch){
  if (!audioCtx) {
    audioCtx = new (window.AudioContext || window.webkitAudioContext)();
    gainNode = audioCtx.createGain();
    gainNode.connect(audioCtx.destination);
    setVolume(document.getElementById('volume').value);
  }
  if ('suspended' === audioCtx.state) {
    audioCtx.resume();
  }
  const unlockBuffer = audioCtx.createBuffer(1, 1, 22050);
  const unlockSrc = audioCtx.createBufferSource();
  unlockSrc.buffer = unlockBuffer;
  unlockSrc.connect(audioCtx.destination);
  unlockSrc.start(0);

  stopPlayback(false);

  const curStatus = await ensureStatus(true);
  const curCh = (curStatus && curStatus.channel) ? String(curStatus.channel).toUpperCase() : '';
  const wantCh = ch ? String(ch).toUpperCase() : '';
  const needMuxTune = !curStatus || !curStatus.current || !curStatus.current.playing || (wantCh && curCh && wantCh !== curCh);

  if (needMuxTune) {
    await tuneOnly(sid, scids, ch);
  } else {
    try {
      const sr = await fetch('/api/stream', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({sid: sid, scids: Number(scids || 0), channel: ch || ''})
      });
      if (!sr.ok) {
        await tuneOnly(sid, scids, ch);
      } else {
        const sj = await sr.json().catch(() => ({}));
        if (sj.decoupled) {
          await new Promise(res => setTimeout(res, 200));
        }
        await refresh();
      }
    } catch (e) {
      await tuneOnly(sid, scids, ch);
    }
  }

  browserStreaming = true;
  browserPlayingKey = svcKey(sid, scids);
  nextStartTime = 0;
  document.getElementById('playerStatus').textContent = 'Playing...';
  if ('mediaSession' in navigator) {
    navigator.mediaSession.playbackState = 'playing';
  }
  renderAllLists();

  const xhr = new XMLHttpRequest();
  xhr.open('GET', '/stream/audio?_=' + Date.now(), true);
  xhr.overrideMimeType('text/plain; charset=x-user-defined');
  streamXhr = xhr;

  let sampleRate = 48000;
  let numChannels = 2;
  let headersParsed = false;
  let lastLength = 0;

  xhr.onprogress = function(){
    if (streamXhr !== xhr) {
      return;
    }
    if (!headersParsed) {
      sampleRate = parseInt(xhr.getResponseHeader('X-Audio-Sample-Rate') || '48000', 10);
      numChannels = parseInt(xhr.getResponseHeader('X-Audio-Channels') || '2', 10);
      headersParsed = true;
    }
    const text = xhr.responseText;
    const newText = text.substring(lastLength);
    lastLength = text.length;
    if (newText.length) {
      const bytes = new Uint8Array(newText.length);
      for (let i = 0; i < newText.length; i++) {
        bytes[i] = newText.charCodeAt(i) & 0xff;
      }
      feedPcm(bytes, numChannels, sampleRate);
    }
  };
  xhr.onloadend = function(){
    if (streamXhr === xhr) {
      streamXhr = null;
      browserStreaming = false;
      browserPlayingKey = '';
      document.getElementById('playerStatus').textContent = 'Not playing';
      renderAllLists();
    }
  };
  xhr.send();
}
)HTML");
#endif

    html += QStringLiteral(R"HTML(
function fmtSync(level){
  return ({0:'No sync', 1:'Null sync', 2:'Full sync'})[level] ?? level;
}
function fmtAudioCodec(audio){
  if (!audio) return '-';
  if (audio.coding === 0) return 'MP2';
  if (audio.coding === 3 || (audio.sbr && audio.parametricStereo)) return 'HE-AAC v2';
  if (audio.coding === 2 || audio.sbr) return 'HE-AAC v1';
  if (audio.coding === 1) return 'AAC-LC';
  return 'DAB+';
}
async function refresh(){
  try {
    const r = await fetch('/api/status');
    const s = await r.json();
    lastStatus = s;

    document.getElementById('ensemble').textContent = s.ensemble && s.ensemble.valid ? (s.ensemble.label || '(unnamed)') : '-';
    document.getElementById('channel').textContent = s.channel || '-';
    document.getElementById('freq').textContent = s.frequencyKHz ? (s.frequencyKHz/1000).toFixed(3) + ' MHz' : '-';
    document.getElementById('sync').textContent = fmtSync(s.syncLevel);
    document.getElementById('snr').textContent = (s.snr ?? 0).toFixed(1) + ' dB';
    document.getElementById('nowplaying').textContent = (s.current && s.current.playing) ? s.current.label : '(none)';
    document.getElementById('audioCodec').textContent = (s.current && s.current.playing) ? fmtAudioCodec(s.current.audio) : '-';
    document.getElementById('dabTime').textContent = s.dabTime || '-';

    const chSel = document.getElementById('channelSelect');
    if (s.channel && chSel && chSel.value !== s.channel && document.activeElement !== chSel) {
      chSel.value = s.channel;
    }

    const cur = s.current || {};
    let titleText = '-';
    if (cur.dlPlusTitle) {
      titleText = cur.dlPlusArtist ? (cur.dlPlusArtist + ' - ' + cur.dlPlusTitle) : cur.dlPlusTitle;
    }
    document.getElementById('title').textContent = titleText;
    document.getElementById('dlsText').textContent = (cur.dls && cur.dls.trim()) ? cur.dls : '-';
    const tags = cur.dlPlusTags || [];
    document.getElementById('dlPlusTags').textContent = tags.length ? tags.map(t => t.label + ': ' + t.text).join(' | ') : '-';

    const adv = s.advanced || {};
    document.getElementById('advEid').textContent = adv.eid ? (adv.eid + (adv.ecc ? (' (ECC ' + adv.ecc + ')') : '')) : '-';
    document.getElementById('advSid').textContent = adv.sid ? (adv.sid + ' (SCIdS ' + (adv.scids ?? 0) + ')') : '-';
    const tiiList = Array.isArray(adv.tiiList) ? adv.tiiList : [];
    const topTii = tiiList.length ? tiiList[0] : null;
    document.getElementById('advTii').textContent = adv.tii ? (adv.tii + (topTii && topTii.levelDb != null ? (' (' + Number(topTii.levelDb).toFixed(1) + ' dB)') : '')) : '-';
    document.getElementById('advTx').textContent = adv.transmitter ? (adv.transmitter + (adv.tiiPowerKw > 0 ? (' (' + Number(adv.tiiPowerKw).toFixed(1) + ' kW)') : '')) : (adv.tii ? 'TII-DB laden / unbekannt' : '-');
    document.getElementById('freqOffset').textContent = (adv.freqOffsetHz != null) ? (adv.freqOffsetHz/1000).toFixed(2) + ' kHz' : '-';
    let brText = adv.bitRate ? (adv.bitRate + ' kbps') : '-';
    if (adv.protection) brText += ' · ' + adv.protection;
    if (adv.subChSize) brText += ' · ' + adv.subChSize + ' CU';
    document.getElementById('advBitRate').textContent = brText;
    const stats = adv.decodingStats || {};
    document.getElementById('fibErrors').textContent = (stats.fibErrorCntr != null) ? (stats.fibErrorCntr + ' / ' + stats.fibCntr) : '-';
    document.getElementById('mscCrcErrors').textContent = (stats.mscCrcErrorCntr != null) ? stats.mscCrcErrorCntr : '-';
    document.getElementById('rsBitErrors').textContent = (stats.rsBitErrorCntr != null) ? stats.rsBitErrorCntr : '-';
    document.getElementById('rsUncorrectable').textContent = (stats.rsUncorrectableCntr != null) ? stats.rsUncorrectableCntr : '-';

    const tiiMulti = document.getElementById('tiiMulti');
    if (tiiMulti) {
      tiiMulti.textContent = tiiList.length
        ? ('Empfangene TII (' + tiiList.length + '): ' + tiiList.map(x => x.code + (x.location ? (' ' + x.location) : '') + ' (' + Number(x.levelDb || 0).toFixed(1) + ' dB)').join(' | '))
        : 'TII-Empfang: Noch kein TII-Signal dekodiert';
    }
    const db = s.tiiDb || {};
    const dbEl = document.getElementById('tiiDbInfo');
    const dbBtn = document.getElementById('tiiUpdateBtn');
    if (dbEl) {
      if (!db.supported) {
        dbEl.textContent = 'TII-Datenbank: FMLIST-Bibliothek nicht einkompiliert';
      } else if (db.updating) {
        dbEl.textContent = 'TII-Datenbank: Wird heruntergeladen...';
      } else if (db.loaded) {
        dbEl.textContent = 'TII-Datenbank: ' + db.count + ' Sender' + (db.lastUpdate ? (' (Stand: ' + db.lastUpdate + ')') : '');
      } else {
        dbEl.textContent = 'TII-Datenbank: Nicht geladen' + (db.status ? (' (' + db.status + ')') : '');
      }
    }
    if (dbBtn) {
      dbBtn.disabled = Boolean(!db.supported || db.updating);
      dbBtn.textContent = db.updating ? 'Lade...' : (db.loaded ? 'TII-DB aktualisieren' : 'TII-DB laden');
    }
    const tiiHint = document.getElementById('tiiTermsHint');
    if (tiiHint) {
      tiiHint.style.display = (db.supported && !db.loaded) ? 'block' : 'none';
    }
    if (db.loaded || db.updating) {
      cancelTiiConfirm();
    }

    renderCuLayout(s);

    const slideImg = document.getElementById('slide');
    const slideVersion = (s.current && s.current.slideVersion) || 0;
    if (slideVersion && slideVersion !== lastSlideVersion) {
      lastSlideVersion = slideVersion;
      slideImg.src = '/api/slideshow?v=' + slideVersion;
      slideImg.classList.add('visible');
    } else if (!slideVersion) {
      lastSlideVersion = 0;
      slideImg.classList.remove('visible');
      slideImg.removeAttribute('src');
    }

    const streamObj = s.stream || {};
    const streamCard = document.getElementById('streamCard');
    const streamSlideImg = document.getElementById('streamSlide');
    if (streamCard) {
      if (streamObj.decoupled) {
        streamCard.style.display = 'flex';
        document.getElementById('streamLabel').textContent = streamObj.label || '-';
        document.getElementById('streamAudioCodec').textContent = fmtAudioCodec(streamObj.audio);
        let sTitle = '-';
        if (streamObj.dlPlusTitle) {
          sTitle = streamObj.dlPlusArtist ? (streamObj.dlPlusArtist + ' - ' + streamObj.dlPlusTitle) : streamObj.dlPlusTitle;
        }
        document.getElementById('streamTitle').textContent = sTitle;
        document.getElementById('streamDls').textContent = (streamObj.dls && streamObj.dls.trim()) ? streamObj.dls : '-';
        const sSlideVer = streamObj.slideVersion || 0;
        if (streamSlideImg) {
          if (sSlideVer && sSlideVer !== lastStreamSlideVersion) {
            lastStreamSlideVersion = sSlideVer;
            streamSlideImg.src = '/api/stream/slideshow?v=' + sSlideVer;
            streamSlideImg.style.display = 'block';
          } else if (!sSlideVer) {
            lastStreamSlideVersion = 0;
            streamSlideImg.style.display = 'none';
            streamSlideImg.removeAttribute('src');
          }
        }
      } else {
        streamCard.style.display = 'none';
        lastStreamSlideVersion = 0;
        if (streamSlideImg) {
          streamSlideImg.style.display = 'none';
          streamSlideImg.removeAttribute('src');
        }
      }
    }

    if ('mediaSession' in navigator) {
      const metaSrc = (streamObj.decoupled && streamObj.sid) ? streamObj : s.current;
      if (metaSrc) {
        const artist = metaSrc.dlPlusArtist || '';
        const title = metaSrc.dlPlusTitle || metaSrc.dls || metaSrc.label || '';
        const sVer = metaSrc.slideVersion || 0;
        const slidePath = (metaSrc === streamObj) ? '/api/stream/slideshow?v=' : '/api/slideshow?v=';
        const artwork = sVer ? [{src: slidePath + sVer}] : [];
        navigator.mediaSession.metadata = new MediaMetadata({
          title: title,
          artist: artist,
          album: (s.ensemble && s.ensemble.label) || '',
          artwork: artwork
        });
      }
    }

    if (browserStreaming) {
      if (streamObj.decoupled && streamObj.sid) {
        browserPlayingKey = svcKey(streamObj.sid, streamObj.scids);
        if (typeof lastSid !== 'undefined') {
          lastSid = streamObj.sid;
          lastScids = Number(streamObj.scids || 0);
          lastCh = s.channel || '';
        }
      } else if (s && s.current && s.current.playing && s.current.sid) {
        browserPlayingKey = svcKey(s.current.sid, s.current.scids);
        if (typeof lastSid !== 'undefined') {
          lastSid = s.current.sid;
          lastScids = Number(s.current.scids || 0);
          lastCh = s.channel || '';
        }
      } else {
        browserPlayingKey = '';
      }
    }
    const pSt = document.getElementById('playerStatus');
    if (pSt) {
      if (browserStreaming) {
        pSt.textContent = streamObj.decoupled
          ? ('Playing (entkoppelt): ' + (streamObj.label || '...'))
          : ('Playing: ' + ((s && s.current && s.current.label) ? s.current.label : '...'));
      } else {
        pSt.textContent = 'Not playing';
      }
    }

    const epgBtn = document.getElementById('epgToggleBtn');
    if (epgBtn) {
      if (s && s.hasEpg) {
        epgBtn.style.display = '';
      } else {
        epgBtn.style.display = 'none';
        if (epgOpen) toggleEpgView(false);
      }
    }
    if (epgOpen && Date.now() - epgLastFetch > 30000) {
      loadEpg(false);
    }

    renderServicesTable(s);
    if (!scanning && Date.now() - lastListRefresh > 6000) {
      lastListRefresh = Date.now();
      loadStationList();
    } else if (scannedLoaded) {
      renderStationList();
    }
  } catch (e) { console.error(e); }
}
const EPG_PX_PER_MIN = 3;
let epgOpen = false;
let epgData = null;
let epgLastFetch = 0;
let epgDragged = false;
let epgSelectedKey = '';

function clearEpgSelection() {
  epgSelectedKey = '';
  const sc = document.getElementById('epgScroll');
  if (sc) sc.querySelectorAll('.epgProg.selected').forEach(el => el.classList.remove('selected'));
  const box = document.getElementById('epgDetail');
  if (box) {
    box.classList.remove('visible');
    box.innerHTML = '';
  }
}

function toggleEpgView(forceState) {
  const layout = document.getElementById('mainLayout');
  const btn = document.getElementById('epgToggleBtn');
  epgOpen = (typeof forceState === 'boolean') ? forceState : !epgOpen;
  if (epgOpen) {
    if (layout) layout.classList.add('epgOpen');
    if (btn) { btn.textContent = 'Zurück'; btn.classList.add('tuned'); }
    loadEpg(true);
  } else {
    if (layout) layout.classList.remove('epgOpen');
    if (btn) { btn.textContent = 'EPG'; btn.classList.remove('tuned'); }
    clearEpgSelection();
  }
}

async function loadEpg(autoScroll) {
  try {
    epgLastFetch = Date.now();
    const r = await fetch('/api/epg');
    const j = await r.json();
    epgData = j;
    renderEpg(j, autoScroll);
  } catch (e) { console.error(e); }
}

function updateEpgDayBadge() {
  const sc = document.getElementById('epgScroll');
  const badge = document.getElementById('epgDayBadge');
  if (!sc || !badge || !epgData) return;
  const midnightX = 1440 * EPG_PX_PER_MIN;
  const viewTrackW = Math.max(0, sc.clientWidth - 155);
  const threshold = midnightX - viewTrackW * 0.35;
  badge.textContent = (sc.scrollLeft >= threshold)
    ? (epgData.tomorrowLabel || 'Morgen')
    : (epgData.todayLabel || 'Heute');
}

function scrollEpgTo(target) {
  clearEpgSelection();
  const sc = document.getElementById('epgScroll');
  if (!sc) return;
  let x = 0;
  if (target === 'tomorrow') {
    x = 1440 * EPG_PX_PER_MIN;
  } else if (target === 'now' && epgData && typeof epgData.nowMinute === 'number') {
    x = Math.max(0, epgData.nowMinute * EPG_PX_PER_MIN - Math.max(100, (sc.clientWidth - 155) * 0.25));
  }
  sc.scrollTo({ left: x, behavior: 'smooth' });
  setTimeout(updateEpgDayBadge, 180);
}

function showEpgDetail(svcLabel, prog) {
  const box = document.getElementById('epgDetail');
  if (!box) return;
  box.innerHTML = '';
  const head = document.createElement('div');
  head.style.cssText = 'display:flex; justify-content:space-between; align-items:center; gap:.5rem; flex-wrap:wrap; margin-bottom:.35rem;';
  const titleEl = document.createElement('strong');
  titleEl.textContent = (svcLabel ? svcLabel + ' · ' : '') + (prog.title || '');
  const timeEl = document.createElement('span');
  timeEl.className = 'muted';
  timeEl.textContent = (prog.dayLabel ? prog.dayLabel + ', ' : '') + prog.startStr + ' – ' + prog.endStr;
  head.appendChild(titleEl);
  head.appendChild(timeEl);
  box.appendChild(head);
  const descEl = document.createElement('div');
  descEl.className = 'muted';
  descEl.style.color = '#d1d5db';
  descEl.textContent = prog.desc || 'Keine Beschreibung vorhanden.';
  box.appendChild(descEl);
  box.classList.add('visible');
}

function renderEpg(data, autoScroll) {
  const sc = document.getElementById('epgScroll');
  if (!sc) return;
  const prevScrollLeft = sc.scrollLeft;
  const prevScrollTop = sc.scrollTop;
  sc.innerHTML = '';
  if (!data || !data.available || !Array.isArray(data.services) || !data.services.length) {
    sc.innerHTML = '<div class="muted" style="padding:1rem;">Aktuell keine EPG-Daten für heute oder morgen vorhanden.</div>';
    return;
  }

  const grid = document.createElement('div');
  grid.className = 'epgGrid';

  const hdr = document.createElement('div');
  hdr.className = 'epgHeaderRow';
  const corner = document.createElement('div');
  corner.className = 'epgCorner';
  corner.textContent = 'Sender';
  hdr.appendChild(corner);

  const ruler = document.createElement('div');
  ruler.className = 'epgRuler';
  for (let h = 0; h < 48; h++) {
    const tick = document.createElement('div');
    tick.className = 'epgTick' + (h === 24 ? ' midnight' : '');
    tick.style.left = (h * 60 * EPG_PX_PER_MIN) + 'px';
    const hh = String(h % 24).padStart(2, '0') + ':00';
    tick.textContent = (h === 24) ? ('00:00 · ' + (data.tomorrowShort || 'Morgen')) : hh;
    ruler.appendChild(tick);
  }
  if (typeof data.nowMinute === 'number') {
    const dot = document.createElement('div');
    dot.className = 'epgNowDot';
    dot.style.left = (data.nowMinute * EPG_PX_PER_MIN) + 'px';
    ruler.appendChild(dot);
  }
  hdr.appendChild(ruler);
  grid.appendChild(hdr);

  let curRowEl = null;
  data.services.forEach(svc => {
    const row = document.createElement('div');
    row.className = 'epgRow' + (svc.isCurrent ? ' epgCurRow' : '');
    if (svc.isCurrent) curRowEl = row;

    const svcCell = document.createElement('div');
    svcCell.className = 'epgSvc';
    svcCell.textContent = svc.label || svc.sid;
    svcCell.title = svc.label || svc.sid;
    row.appendChild(svcCell);

    const track = document.createElement('div');
    track.className = 'epgTrack';
    (svc.programs || []).forEach(pr => {
      const leftPx = pr.startMin * EPG_PX_PER_MIN;
      const widthPx = Math.max(22, (pr.endMin - pr.startMin) * EPG_PX_PER_MIN - 2);
      const pKey = svc.sid + ':' + pr.startMin;
      const item = document.createElement('div');
      item.className = 'epgProg' + (pr.isNow ? ' isNow' : '') + (pKey === epgSelectedKey ? ' selected' : '');
      item.style.left = leftPx + 'px';
      item.style.width = widthPx + 'px';
      item.title = pr.startStr + '–' + pr.endStr + ' · ' + pr.title;

      const tEl = document.createElement('div');
      tEl.className = 'epgProgTitle';
      tEl.textContent = pr.title;
      const tmEl = document.createElement('div');
      tmEl.className = 'epgProgTime';
      tmEl.textContent = pr.startStr + '–' + pr.endStr;
      item.appendChild(tEl);
      item.appendChild(tmEl);

      item.onclick = () => {
        if (epgDragged) return;
        if (epgSelectedKey === pKey) {
          clearEpgSelection();
          return;
        }
        epgSelectedKey = pKey;
        sc.querySelectorAll('.epgProg.selected').forEach(el => el.classList.remove('selected'));
        item.classList.add('selected');
        showEpgDetail(svc.label || svc.sid, pr);
      };
      track.appendChild(item);
    });
    row.appendChild(track);
    grid.appendChild(row);
  });

  if (typeof data.nowMinute === 'number') {
    const nowLine = document.createElement('div');
    nowLine.className = 'epgNowLine';
    nowLine.style.left = (155 + data.nowMinute * EPG_PX_PER_MIN) + 'px';
    grid.appendChild(nowLine);
  }

  sc.appendChild(grid);

  if (autoScroll) {
    const targetX = (typeof data.nowMinute === 'number')
      ? Math.max(0, data.nowMinute * EPG_PX_PER_MIN - Math.max(100, (sc.clientWidth - 155) * 0.25))
      : 0;
    sc.scrollLeft = targetX;
    if (curRowEl) {
      sc.scrollTop = Math.max(0, curRowEl.offsetTop - sc.clientHeight * 0.35);
    }
  } else {
    sc.scrollLeft = prevScrollLeft;
    sc.scrollTop = prevScrollTop;
  }
  updateEpgDayBadge();
}

(function initEpgScrollHandlers(){
  const sc = document.getElementById('epgScroll');
  if (!sc) return;
  let down = false, startX = 0, startLeft = 0;
  sc.addEventListener('scroll', updateEpgDayBadge, { passive: true });
  sc.addEventListener('mousedown', (e) => {
    if (e.button !== 0) return;
    down = true;
    epgDragged = false;
    startX = e.clientX;
    startLeft = sc.scrollLeft;
    sc.classList.add('dragging');
  });
  window.addEventListener('mousemove', (e) => {
    if (!down) return;
    const dx = e.clientX - startX;
    if (Math.abs(dx) > 5) epgDragged = true;
    if (epgDragged) sc.scrollLeft = startLeft - dx;
  });
  window.addEventListener('mouseup', () => {
    if (!down) return;
    down = false;
    sc.classList.remove('dragging');
    setTimeout(() => { epgDragged = false; }, 0);
  });
  sc.addEventListener('wheel', (e) => {
    if (sc.scrollHeight <= sc.clientHeight && Math.abs(e.deltaY) > Math.abs(e.deltaX)) {
      e.preventDefault();
      sc.scrollLeft += e.deltaY;
    }
  }, { passive: false });
})();

loadChannels().then(refresh);
loadStationList();
setInterval(refresh, 1500);
</script>
</body>
</html>
)HTML");

    return html;
}
