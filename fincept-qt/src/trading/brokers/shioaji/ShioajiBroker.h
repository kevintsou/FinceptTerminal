#pragma once
// ShioajiBroker — 永豐金 Shioaji broker integration for Taiwan markets (TWSE/TPEX).
//
// Shioaji exposes only a Python SDK (no public REST API), so this adapter spawns
// a long-running Python daemon (shioaji_bridge.py) and communicates via
// stdin/stdout JSON-RPC.  A single daemon process is kept alive per credential
// set; it is restarted automatically if it crashes.

#include "trading/BrokerInterface.h"

#include <QJsonObject>
#include <QMutex>
#include <QProcess>

namespace fincept::trading {

class ShioajiBroker : public IBroker {
  public:
    ShioajiBroker();
    ~ShioajiBroker() override;

    BrokerId id() const override { return BrokerId::Shioaji; }
    const char* name() const override { return "Shioaji (永豐)"; }
    const char* base_url() const override { return "https://api.sinopac.com"; }
    const char* ws_adapter_name() const override { return "shioaji"; }

    BrokerProfile profile() const override;

    // --- Authentication ---
    TokenExchangeResponse exchange_token(const QString& api_key, const QString& api_secret,
                                         const QString& auth_code) override;

    // --- Orders ---
    OrderPlaceResponse place_order(const BrokerCredentials& creds, const UnifiedOrder& order) override;
    ApiResponse<QJsonObject> modify_order(const BrokerCredentials& creds, const QString& order_id,
                                          const QJsonObject& modifications) override;
    ApiResponse<QJsonObject> cancel_order(const BrokerCredentials& creds, const QString& order_id) override;
    ApiResponse<QVector<BrokerOrderInfo>> get_orders(const BrokerCredentials& creds) override;
    ApiResponse<QJsonObject> get_trade_book(const BrokerCredentials& creds) override;

    // --- Portfolio ---
    ApiResponse<QVector<BrokerPosition>> get_positions(const BrokerCredentials& creds) override;
    ApiResponse<QVector<BrokerHolding>> get_holdings(const BrokerCredentials& creds) override;
    ApiResponse<BrokerFunds> get_funds(const BrokerCredentials& creds) override;

    // --- Market Data ---
    ApiResponse<QVector<BrokerQuote>> get_quotes(const BrokerCredentials& creds,
                                                 const QVector<QString>& symbols) override;
    ApiResponse<QVector<BrokerCandle>> get_history(const BrokerCredentials& creds, const QString& symbol,
                                                   const QString& resolution, const QString& from_date,
                                                   const QString& to_date) override;

  protected:
    QMap<QString, QString> auth_headers(const BrokerCredentials& creds) const override;

  private:
    // JSON-RPC call to the daemon.  Ensures the daemon is alive for the given
    // credentials before sending.  Returns parsed response object.
    // op: operation name, args: additional fields merged into the request.
    QJsonObject call(const BrokerCredentials& creds, const QString& op,
                     const QJsonObject& args = {}) const;

    // Ensure the daemon process is running for the given credentials.
    // Must be called with bridge_mutex_ held.
    bool ensure_daemon(const BrokerCredentials& creds) const;

    // Kill the daemon unconditionally.
    void kill_daemon() const;

    // Locate shioaji_bridge.py on disk.
    static QString bridge_script();

    // Resolve whether to use simulation mode from creds.additional_data.
    static bool is_simulation(const BrokerCredentials& creds);

    mutable QMutex bridge_mutex_;
    mutable QProcess* daemon_ = nullptr;
    mutable QString daemon_api_key_;
    mutable int next_id_ = 1;
};

} // namespace fincept::trading
