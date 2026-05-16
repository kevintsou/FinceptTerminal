#include "trading/brokers/shioaji/ShioajiBroker.h"

#include "core/logging/Logger.h"
#include "python/PythonRunner.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QJsonDocument>
#include <QMutexLocker>

namespace fincept::trading {

static constexpr const char* TAG = "Shioaji";
static constexpr int kDaemonTimeoutMs = 30000;

static int64_t now_ts() {
    return QDateTime::currentSecsSinceEpoch();
}

ShioajiBroker::ShioajiBroker() = default;

ShioajiBroker::~ShioajiBroker() {
    kill_daemon();
}

BrokerProfile ShioajiBroker::profile() const {
    return BrokerProfile{
        .id = "shioaji",
        .display_name = "Shioaji (永豐)",
        .region = "TW",
        .currency = "TWD",
        .credential_fields =
            {
                {CredentialField::ApiKey, "API Key", "永豐 API Key", false},
                {CredentialField::ApiSecret, "Secret Key", "永豐 Secret Key", true},
                {CredentialField::Environment, "Environment", "live / simulation", false},
            },
        .exchanges = {"TWSE", "TPEX"},
        .product_types =
            {
                {"當沖 (Intraday)", ProductType::Intraday},
                {"現股 (Delivery)", ProductType::Delivery},
                {"融資 (Margin Long)", ProductType::Margin},
            },
        .supports_intraday = true,
        .supports_bracket_order = false,
        .supports_cover_order = false,
        .has_native_paper = true,
        .default_paper_balance = 1000000.0,
        .default_watchlist = {"2330", "2454", "2317", "2412", "2881", "2882", "2308", "3711", "2303", "6505"},
        .default_symbol = "2330",
        .default_exchange = "TWSE",
        .brokerage_info = "手續費 0.1425%（買賣各），證交稅 0.3%（賣出）",
    };
}

// ─── Authentication ──────────────────────────────────────────────────────────

TokenExchangeResponse ShioajiBroker::exchange_token(const QString& api_key, const QString& api_secret,
                                                     const QString& /*auth_code*/) {
    // Validate credentials by starting the daemon and running a ping
    BrokerCredentials test_creds;
    test_creds.broker_id = "shioaji";
    test_creds.api_key = api_key;
    test_creds.api_secret = api_secret;

    auto result = call(test_creds, "ping");
    TokenExchangeResponse resp;
    if (result.value("success").toBool()) {
        resp.success = true;
        resp.access_token = api_key; // Shioaji uses api_key directly; no separate token
        resp.user_id = result.value("data").toObject().value("account_id").toString();
        LOG_INFO(TAG, QString("Login OK: account=%1").arg(resp.user_id));
    } else {
        resp.error = result.value("error").toString("Login failed");
        LOG_ERROR(TAG, QString("Login failed: %1").arg(resp.error));
    }
    return resp;
}

// ─── Orders ──────────────────────────────────────────────────────────────────

OrderPlaceResponse ShioajiBroker::place_order(const BrokerCredentials& creds, const UnifiedOrder& order) {
    // Map unified types to Shioaji wire values
    QString action = (order.side == OrderSide::Buy) ? "Buy" : "Sell";

    QString price_type;
    if (order.order_type == OrderType::Market)
        price_type = "MKP"; // Market with Protection (required by TWSE)
    else
        price_type = "LMT"; // Limit

    // Shioaji order_type: ROD (day), IOC, FOK
    QString order_type = "ROD";
    if (order.validity == "IOC")
        order_type = "IOC";
    else if (order.validity == "FOK")
        order_type = "FOK";

    QJsonObject args{
        {"symbol", order.symbol},
        {"exchange", order.exchange},
        {"action", action},
        {"price", order.price},
        {"quantity", static_cast<int>(order.quantity)},
        {"price_type", price_type},
        {"order_type", order_type},
        {"intraday", order.product_type == ProductType::Intraday},
    };

    auto res = call(creds, "place_order", args);
    OrderPlaceResponse resp;
    if (res.value("success").toBool()) {
        resp.success = true;
        resp.order_id = res.value("data").toObject().value("order_id").toString();
    } else {
        resp.error = res.value("error").toString("Order placement failed");
        if (res.value("token_expired").toBool())
            resp.error = "[TOKEN_EXPIRED] " + resp.error;
    }
    return resp;
}

ApiResponse<QJsonObject> ShioajiBroker::modify_order(const BrokerCredentials& creds, const QString& order_id,
                                                      const QJsonObject& modifications) {
    QJsonObject args = modifications;
    args["order_id"] = order_id;
    auto res = call(creds, "modify_order", args);
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Modify failed"), ts};
    return {true, res.value("data").toObject(), "", ts};
}

ApiResponse<QJsonObject> ShioajiBroker::cancel_order(const BrokerCredentials& creds, const QString& order_id) {
    auto res = call(creds, "cancel_order", {{"order_id", order_id}});
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Cancel failed"), ts};
    return {true, res.value("data").toObject(), "", ts};
}

ApiResponse<QVector<BrokerOrderInfo>> ShioajiBroker::get_orders(const BrokerCredentials& creds) {
    auto res = call(creds, "get_orders");
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get orders failed"), ts};

    QVector<BrokerOrderInfo> orders;
    for (const auto& v : res.value("data").toArray()) {
        auto o = v.toObject();
        BrokerOrderInfo info;
        info.order_id = o.value("order_id").toString();
        info.symbol = o.value("symbol").toString();
        info.exchange = o.value("exchange").toString();
        info.side = o.value("action").toString();
        info.order_type = o.value("price_type").toString();
        info.product_type = o.value("order_type").toString();
        info.quantity = o.value("quantity").toDouble();
        info.price = o.value("price").toDouble();
        info.filled_qty = o.value("filled_quantity").toDouble();
        info.avg_price = o.value("avg_price").toDouble();
        info.status = o.value("status").toString();
        info.timestamp = o.value("order_time").toString();
        info.message = o.value("msg").toString();
        orders.append(info);
    }
    return {true, orders, "", ts};
}

ApiResponse<QJsonObject> ShioajiBroker::get_trade_book(const BrokerCredentials& creds) {
    auto res = call(creds, "get_trade_book");
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get trade book failed"), ts};
    return {true, res.value("data").toObject(), "", ts};
}

// ─── Portfolio ───────────────────────────────────────────────────────────────

ApiResponse<QVector<BrokerPosition>> ShioajiBroker::get_positions(const BrokerCredentials& creds) {
    auto res = call(creds, "get_positions");
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get positions failed"), ts};

    QVector<BrokerPosition> positions;
    for (const auto& v : res.value("data").toArray()) {
        auto p = v.toObject();
        BrokerPosition pos;
        pos.symbol = p.value("symbol").toString();
        pos.exchange = p.value("exchange").toString("TWSE");
        pos.product_type = p.value("product_type").toString("Delivery");
        pos.quantity = p.value("quantity").toDouble();
        pos.avg_price = p.value("avg_price").toDouble();
        pos.ltp = p.value("last_price").toDouble();
        pos.pnl = p.value("pnl").toDouble();
        pos.day_pnl = p.value("day_pnl").toDouble();
        pos.side = pos.quantity >= 0 ? "Buy" : "Sell";
        double cost = std::abs(pos.avg_price * pos.quantity);
        pos.pnl_pct = cost > 0 ? (pos.pnl / cost) * 100.0 : 0.0;
        positions.append(pos);
    }
    return {true, positions, "", ts};
}

ApiResponse<QVector<BrokerHolding>> ShioajiBroker::get_holdings(const BrokerCredentials& creds) {
    auto res = call(creds, "get_holdings");
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get holdings failed"), ts};

    QVector<BrokerHolding> holdings;
    for (const auto& v : res.value("data").toArray()) {
        auto h = v.toObject();
        BrokerHolding hold;
        hold.symbol = h.value("symbol").toString();
        hold.exchange = h.value("exchange").toString("TWSE");
        hold.quantity = h.value("quantity").toDouble();
        hold.avg_price = h.value("avg_price").toDouble();
        hold.ltp = h.value("last_price").toDouble();
        hold.invested_value = hold.quantity * hold.avg_price;
        hold.current_value = hold.quantity * hold.ltp;
        hold.pnl = hold.current_value - hold.invested_value;
        hold.pnl_pct = hold.invested_value > 0 ? (hold.pnl / hold.invested_value) * 100.0 : 0.0;
        holdings.append(hold);
    }
    return {true, holdings, "", ts};
}

ApiResponse<BrokerFunds> ShioajiBroker::get_funds(const BrokerCredentials& creds) {
    auto res = call(creds, "get_funds");
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get funds failed"), ts};

    auto d = res.value("data").toObject();
    BrokerFunds funds;
    funds.available_balance = d.value("available_balance").toDouble();
    funds.used_margin = d.value("used_margin").toDouble();
    funds.total_balance = d.value("acc_balance").toDouble();
    funds.collateral = d.value("collateral").toDouble(0.0);
    funds.raw_data = d;
    return {true, funds, "", ts};
}

// ─── Market Data ─────────────────────────────────────────────────────────────

ApiResponse<QVector<BrokerQuote>> ShioajiBroker::get_quotes(const BrokerCredentials& creds,
                                                             const QVector<QString>& symbols) {
    QJsonArray sym_arr;
    for (const auto& s : symbols)
        sym_arr.append(s);

    auto res = call(creds, "get_quotes", {{"symbols", sym_arr}});
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get quotes failed"), ts};

    QVector<BrokerQuote> quotes;
    for (const auto& v : res.value("data").toArray()) {
        auto q = v.toObject();
        BrokerQuote quote;
        quote.symbol = q.value("symbol").toString();
        quote.ltp = q.value("close").toDouble();
        quote.open = q.value("open").toDouble();
        quote.high = q.value("high").toDouble();
        quote.low = q.value("low").toDouble();
        quote.close = q.value("close").toDouble();
        quote.volume = q.value("volume").toDouble();
        quote.bid = q.value("bid_price").toDouble();
        quote.ask = q.value("ask_price").toDouble();
        quote.bid_size = q.value("bid_volume").toDouble();
        quote.ask_size = q.value("ask_volume").toDouble();
        double prev_close = q.value("prev_close").toDouble();
        if (prev_close > 0) {
            quote.change = quote.close - prev_close;
            quote.change_pct = (quote.change / prev_close) * 100.0;
        }
        quote.timestamp = ts;
        quotes.append(quote);
    }
    return {true, quotes, "", ts};
}

ApiResponse<QVector<BrokerCandle>> ShioajiBroker::get_history(const BrokerCredentials& creds, const QString& symbol,
                                                               const QString& resolution, const QString& from_date,
                                                               const QString& to_date) {
    // Map resolution to Shioaji frequency
    // Shioaji supports: 1, 5, 10, 15, 30, 60 (minutes), Day, Week, Month
    static const QMap<QString, QString> res_map = {
        {"1", "1"}, {"1m", "1"}, {"5", "5"}, {"5m", "5"}, {"10", "10"}, {"10m", "10"},
        {"15", "15"}, {"15m", "15"}, {"30", "30"}, {"30m", "30"}, {"60", "60"},
        {"60m", "60"}, {"1h", "60"}, {"D", "Day"}, {"1D", "Day"}, {"day", "Day"},
        {"W", "Week"}, {"1W", "Week"}, {"M", "Month"}, {"1M", "Month"},
    };
    QString freq = res_map.value(resolution, "Day");

    auto res = call(creds, "get_history", {
        {"symbol", symbol},
        {"frequency", freq},
        {"from", from_date},
        {"to", to_date},
    });
    int64_t ts = now_ts();
    if (!res.value("success").toBool())
        return {false, std::nullopt, res.value("error").toString("Get history failed"), ts};

    QVector<BrokerCandle> candles;
    for (const auto& v : res.value("data").toArray()) {
        auto c = v.toObject();
        BrokerCandle bc;
        bc.timestamp = c.value("ts").toVariant().toLongLong();
        bc.open = c.value("Open").toDouble();
        bc.high = c.value("High").toDouble();
        bc.low = c.value("Low").toDouble();
        bc.close = c.value("Close").toDouble();
        bc.volume = c.value("Volume").toDouble();
        candles.append(bc);
    }
    return {true, candles, "", ts};
}

// ─── Auth headers (unused — communication is via stdin/stdout) ───────────────

QMap<QString, QString> ShioajiBroker::auth_headers(const BrokerCredentials& /*creds*/) const {
    return {};
}

// ─── Daemon management ───────────────────────────────────────────────────────

bool ShioajiBroker::is_simulation(const BrokerCredentials& creds) {
    return creds.additional_data == "simulation" || creds.additional_data == "paper";
}

QString ShioajiBroker::bridge_script() {
    // Look for shioaji_bridge.py next to the scripts directory
    auto& runner = fincept::python::PythonRunner::instance();
    QString dir = runner.scripts_dir();
    QStringList candidates = {
        dir + "/brokers/shioaji_bridge.py",
        dir + "/shioaji_bridge.py",
        QCoreApplication::applicationDirPath() + "/scripts/brokers/shioaji_bridge.py",
    };
    for (const auto& p : candidates) {
        if (QFile::exists(p))
            return p;
    }
    LOG_WARN(TAG, "shioaji_bridge.py not found in scripts dir: " + dir);
    return candidates.first(); // Return primary path even if missing, for error messaging
}

bool ShioajiBroker::ensure_daemon(const BrokerCredentials& creds) const {
    // Already alive for the same credentials?
    if (daemon_ && daemon_->state() == QProcess::Running && daemon_api_key_ == creds.api_key)
        return true;

    // Kill stale daemon
    if (daemon_) {
        LOG_INFO(TAG, "Restarting daemon for new credentials");
        kill_daemon();
    }

    auto& runner = fincept::python::PythonRunner::instance();
    if (!runner.is_available()) {
        LOG_ERROR(TAG, "Python not available — cannot start shioaji bridge");
        return false;
    }

    QString script = bridge_script();
    QStringList args = {
        script,
        "--api-key", creds.api_key,
        "--secret-key", creds.api_secret,
    };
    if (is_simulation(creds))
        args << "--simulation";

    daemon_ = new QProcess();
    daemon_->setProgram(runner.python_path());
    daemon_->setArguments(args);
    daemon_->setProcessEnvironment(runner.build_python_env());
    daemon_->setProcessChannelMode(QProcess::SeparateChannels);
    daemon_->start();

    if (!daemon_->waitForStarted(10000)) {
        LOG_ERROR(TAG, "Failed to start shioaji_bridge.py: " + daemon_->errorString());
        delete daemon_;
        daemon_ = nullptr;
        return false;
    }

    // Wait for the "ready" line from the bridge (login completed)
    while (daemon_->state() == QProcess::Running) {
        if (!daemon_->waitForReadyRead(kDaemonTimeoutMs)) {
            LOG_ERROR(TAG, "Timeout waiting for shioaji bridge ready signal");
            kill_daemon();
            return false;
        }
        QString line = QString::fromUtf8(daemon_->readLine()).trimmed();
        if (line.isEmpty())
            continue;
        auto obj = QJsonDocument::fromJson(line.toUtf8()).object();
        if (obj.value("type").toString() == "ready") {
            bool ok = obj.value("success").toBool();
            if (!ok) {
                LOG_ERROR(TAG, "Bridge login failed: " + obj.value("error").toString());
                kill_daemon();
                return false;
            }
            LOG_INFO(TAG, "Shioaji bridge ready: " + obj.value("message").toString());
            daemon_api_key_ = creds.api_key;
            return true;
        }
        if (obj.value("type").toString() == "error") {
            LOG_ERROR(TAG, "Bridge startup error: " + obj.value("message").toString());
            kill_daemon();
            return false;
        }
    }

    LOG_ERROR(TAG, "Bridge process exited during startup");
    kill_daemon();
    return false;
}

void ShioajiBroker::kill_daemon() const {
    if (!daemon_)
        return;
    daemon_->write("{\"op\":\"shutdown\"}\n");
    daemon_->waitForFinished(3000);
    if (daemon_->state() != QProcess::NotRunning)
        daemon_->kill();
    delete daemon_;
    daemon_ = nullptr;
    daemon_api_key_.clear();
}

QJsonObject ShioajiBroker::call(const BrokerCredentials& creds, const QString& op,
                                  const QJsonObject& args) const {
    QMutexLocker lock(&bridge_mutex_);

    if (!ensure_daemon(creds))
        return {{"success", false}, {"error", "Shioaji bridge not available"}};

    // Build JSON-RPC request
    int id = next_id_++;
    QJsonObject req = args;
    req["id"] = id;
    req["op"] = op;

    QByteArray line = QJsonDocument(req).toJson(QJsonDocument::Compact) + "\n";
    daemon_->write(line);
    if (!daemon_->waitForBytesWritten(5000)) {
        LOG_ERROR(TAG, "Write timeout for op=" + op);
        kill_daemon();
        return {{"success", false}, {"error", "Write timeout"}};
    }

    // Read response lines until we find one matching our id
    while (daemon_->state() == QProcess::Running) {
        if (!daemon_->waitForReadyRead(kDaemonTimeoutMs)) {
            LOG_ERROR(TAG, QString("Read timeout for op=%1 id=%2").arg(op).arg(id));
            kill_daemon();
            return {{"success", false}, {"error", "Read timeout"}};
        }
        while (daemon_->canReadLine()) {
            QString resp_line = QString::fromUtf8(daemon_->readLine()).trimmed();
            if (resp_line.isEmpty())
                continue;
            auto obj = QJsonDocument::fromJson(resp_line.toUtf8()).object();
            if (obj.value("id").toInt() == id)
                return obj;
            // Log unexpected lines (e.g. status messages from streaming)
            LOG_DEBUG(TAG, "Bridge extra line: " + resp_line.left(200));
        }
    }

    LOG_ERROR(TAG, "Bridge process exited while waiting for response to op=" + op);
    kill_daemon();
    return {{"success", false}, {"error", "Bridge process exited unexpectedly"}};
}

} // namespace fincept::trading
