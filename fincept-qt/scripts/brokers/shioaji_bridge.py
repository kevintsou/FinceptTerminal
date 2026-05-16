"""
shioaji_bridge.py — 永豐 Shioaji broker bridge daemon for FinceptTerminal.

Spawned by ShioajiBroker.cpp as a long-running subprocess.
Communicates via stdin/stdout JSON-RPC:

  Startup output:
    {"type": "ready", "success": true, "message": "Logged in as CA1234"}
    {"type": "ready", "success": false, "error": "Invalid credentials"}

  Request (stdin, one JSON per line):
    {"id": 1, "op": "get_positions"}
    {"id": 2, "op": "place_order", "symbol": "2330", "exchange": "TWSE",
     "action": "Buy", "price": 600.0, "quantity": 1,
     "price_type": "LMT", "order_type": "ROD", "intraday": false}

  Response (stdout, one JSON per line):
    {"id": 1, "success": true, "data": [...]}
    {"id": 2, "success": false, "error": "..."}

Supported operations:
  ping          — health-check; returns account info
  place_order   — place a stock order
  modify_order  — modify an existing order
  cancel_order  — cancel an order
  get_orders    — list today's orders
  get_trade_book— list today's executed trades
  get_positions — intraday positions
  get_holdings  — long-term stock holdings
  get_funds     — account balance / margin
  get_quotes    — real-time snapshots for a list of symbols
  get_history   — OHLCV k-bars
  shutdown      — gracefully exit
"""

import argparse
import json
import sys
import traceback
from datetime import date, datetime


# ─────────────────────────────────────────────────────────────────────────────
# Helpers
# ─────────────────────────────────────────────────────────────────────────────

def emit(obj: dict):
    try:
        print(json.dumps(obj, default=str), flush=True)
    except Exception:
        pass


def emit_ready(success: bool, message: str = "", error: str = ""):
    emit({"type": "ready", "success": success, "message": message, "error": error})


def ok(req_id: int, data):
    emit({"id": req_id, "success": True, "data": data})


def err(req_id: int, message: str, token_expired: bool = False):
    emit({"id": req_id, "success": False, "error": message, "token_expired": token_expired})


# ─────────────────────────────────────────────────────────────────────────────
# Shioaji helpers
# ─────────────────────────────────────────────────────────────────────────────

def _exchange_code(exchange: str) -> str:
    mapping = {"TWSE": "TSE", "TSE": "TSE", "TPEX": "OTC", "OTC": "OTC"}
    return mapping.get(exchange.upper(), "TSE")


def _get_contract(api, symbol: str, exchange: str):
    """Resolve a Shioaji contract from symbol + exchange."""
    exch = _exchange_code(exchange)
    try:
        if exch == "TSE":
            return api.Contracts.Stocks.TSE[symbol]
        else:
            return api.Contracts.Stocks.OTC[symbol]
    except (KeyError, AttributeError):
        return None


def _serialize_order(trade) -> dict:
    """Convert a Shioaji Trade object to a plain dict."""
    o = trade.order
    s = trade.status
    return {
        "order_id": o.id if hasattr(o, "id") else str(o),
        "symbol": trade.contract.code if hasattr(trade, "contract") else "",
        "exchange": "TWSE",
        "action": str(o.action),
        "price": float(o.price),
        "quantity": int(o.quantity),
        "price_type": str(o.price_type),
        "order_type": str(o.order_type),
        "filled_quantity": int(s.deal_quantity) if hasattr(s, "deal_quantity") else 0,
        "avg_price": float(s.avg_price) if hasattr(s, "avg_price") else 0.0,
        "status": str(s.status),
        "order_time": str(s.order_datetime) if hasattr(s, "order_datetime") else "",
        "msg": str(s.msg) if hasattr(s, "msg") else "",
    }


# ─────────────────────────────────────────────────────────────────────────────
# Operation handlers
# ─────────────────────────────────────────────────────────────────────────────

def handle_ping(api, req: dict):
    try:
        accounts = api.list_accounts()
        account_id = str(accounts[0].account_id) if accounts else ""
        ok(req["id"], {"account_id": account_id, "accounts": len(accounts)})
    except Exception as e:
        err(req["id"], str(e))


def handle_place_order(api, req: dict):
    import shioaji as sj

    symbol = req.get("symbol", "")
    exchange = req.get("exchange", "TWSE")
    contract = _get_contract(api, symbol, exchange)
    if contract is None:
        err(req["id"], f"Contract not found: {symbol}/{exchange}")
        return

    action_str = req.get("action", "Buy")
    action = sj.constant.Action.Buy if action_str == "Buy" else sj.constant.Action.Sell

    price_type_str = req.get("price_type", "LMT")
    price_type_map = {
        "LMT": sj.constant.StockPriceType.LMT,
        "MKT": sj.constant.StockPriceType.MKT,
        "MKP": sj.constant.StockPriceType.MKP,
    }
    price_type = price_type_map.get(price_type_str, sj.constant.StockPriceType.LMT)

    order_type_str = req.get("order_type", "ROD")
    order_type_map = {
        "ROD": sj.constant.OrderType.ROD,
        "IOC": sj.constant.OrderType.IOC,
        "FOK": sj.constant.OrderType.FOK,
    }
    order_type = order_type_map.get(order_type_str, sj.constant.OrderType.ROD)

    daytrade = sj.constant.StockOrderLot.Common
    if req.get("intraday", False):
        daytrade = sj.constant.StockOrderLot.IntradayOdd

    try:
        order = api.Order(
            price=float(req.get("price", 0)),
            quantity=int(req.get("quantity", 1)),
            action=action,
            price_type=price_type,
            order_type=order_type,
            order_lot=daytrade,
            account=api.stock_account,
        )
        trade = api.place_order(contract, order)
        ok(req["id"], _serialize_order(trade))
    except Exception as e:
        err(req["id"], str(e))


def handle_modify_order(api, req: dict):
    import shioaji as sj

    order_id = req.get("order_id", "")
    try:
        # Get today's orders and find by id
        trades = api.list_trades()
        target = next((t for t in trades if t.order.id == order_id), None)
        if target is None:
            err(req["id"], f"Order not found: {order_id}")
            return

        price = req.get("price")
        quantity = req.get("quantity")
        api.update_order(target, price=price, qty=quantity)
        ok(req["id"], {"order_id": order_id, "modified": True})
    except Exception as e:
        err(req["id"], str(e))


def handle_cancel_order(api, req: dict):
    order_id = req.get("order_id", "")
    try:
        trades = api.list_trades()
        target = next((t for t in trades if t.order.id == order_id), None)
        if target is None:
            err(req["id"], f"Order not found: {order_id}")
            return
        api.cancel_order(target)
        ok(req["id"], {"order_id": order_id, "cancelled": True})
    except Exception as e:
        err(req["id"], str(e))


def handle_get_orders(api, req: dict):
    try:
        api.update_status(api.stock_account)
        trades = api.list_trades()
        ok(req["id"], [_serialize_order(t) for t in trades])
    except Exception as e:
        err(req["id"], str(e))


def handle_get_trade_book(api, req: dict):
    try:
        api.update_status(api.stock_account)
        trades = api.list_trades()
        # Return only filled/partial-filled
        filled = [_serialize_order(t) for t in trades
                  if str(t.status.status) in ("Filled", "PartFilled")]
        ok(req["id"], {"trades": filled, "total": len(filled)})
    except Exception as e:
        err(req["id"], str(e))


def handle_get_positions(api, req: dict):
    try:
        positions = api.list_positions(api.stock_account)
        result = []
        for p in positions:
            result.append({
                "symbol": p.code,
                "exchange": "TWSE",
                "product_type": "Delivery",
                "quantity": float(p.quantity),
                "avg_price": float(p.price),
                "last_price": float(p.last_price) if hasattr(p, "last_price") else 0.0,
                "pnl": float(p.pnl) if hasattr(p, "pnl") else 0.0,
                "day_pnl": float(p.yd_profit_loss) if hasattr(p, "yd_profit_loss") else 0.0,
            })
        ok(req["id"], result)
    except Exception as e:
        err(req["id"], str(e))


def handle_get_holdings(api, req: dict):
    try:
        holdings = api.list_holdings(api.stock_account)
        result = []
        for h in holdings:
            result.append({
                "symbol": h.code,
                "exchange": "TWSE",
                "quantity": float(h.quantity),
                "avg_price": float(h.price),
                "last_price": float(h.last_price) if hasattr(h, "last_price") else 0.0,
            })
        ok(req["id"], result)
    except Exception as e:
        err(req["id"], str(e))


def handle_get_funds(api, req: dict):
    try:
        balance = api.account_balance()
        ok(req["id"], {
            "acc_balance": float(balance.acc_balance),
            "available_balance": float(balance.available_balance),
            "used_margin": float(balance.acc_balance - balance.available_balance),
            "collateral": 0.0,
        })
    except Exception as e:
        err(req["id"], str(e))


def handle_get_quotes(api, req: dict):
    try:
        symbols = req.get("symbols", [])
        contracts = []
        for sym in symbols:
            # Support "TWSE:2330" or plain "2330"
            if ":" in str(sym):
                exch, code = str(sym).split(":", 1)
            else:
                exch, code = "TWSE", str(sym)
            c = _get_contract(api, code, exch)
            if c:
                contracts.append((code, c))

        if not contracts:
            ok(req["id"], [])
            return

        snapshots = api.snapshots([c for _, c in contracts])
        result = []
        for (sym, _), snap in zip(contracts, snapshots):
            result.append({
                "symbol": sym,
                "open": float(snap.open),
                "high": float(snap.high),
                "low": float(snap.low),
                "close": float(snap.close),
                "volume": float(snap.volume),
                "bid_price": float(snap.buy_price) if hasattr(snap, "buy_price") else 0.0,
                "ask_price": float(snap.sell_price) if hasattr(snap, "sell_price") else 0.0,
                "bid_volume": float(snap.buy_volume) if hasattr(snap, "buy_volume") else 0.0,
                "ask_volume": float(snap.sell_volume) if hasattr(snap, "sell_volume") else 0.0,
                "prev_close": float(snap.close) if hasattr(snap, "reference") else 0.0,
            })
        ok(req["id"], result)
    except Exception as e:
        err(req["id"], str(e))


def handle_get_history(api, req: dict):
    try:
        symbol = req.get("symbol", "")
        exchange = req.get("exchange", "TWSE")
        freq = req.get("frequency", "Day")
        from_str = req.get("from", str(date.today()))
        to_str = req.get("to", str(date.today()))

        # Support "EXCH:SYMBOL" notation
        if ":" in symbol:
            exchange, symbol = symbol.split(":", 1)

        contract = _get_contract(api, symbol, exchange)
        if contract is None:
            err(req["id"], f"Contract not found: {symbol}")
            return

        from_date = date.fromisoformat(from_str[:10])
        to_date = date.fromisoformat(to_str[:10])

        # Minute-level vs daily
        is_intraday = str(freq).isdigit()

        if is_intraday:
            kbars = api.kbars(
                contract,
                start=str(from_date),
                end=str(to_date),
                timeout=10,
            )
        else:
            kbars = api.kbars(
                contract,
                start=str(from_date),
                end=str(to_date),
                timeout=10,
            )

        candles = []
        if kbars and hasattr(kbars, "ts"):
            import pandas as pd
            df = pd.DataFrame(kbars)
            for _, row in df.iterrows():
                ts_val = row.get("ts", row.get("Open_Time", 0))
                if hasattr(ts_val, "timestamp"):
                    ts_int = int(ts_val.timestamp())
                else:
                    ts_int = int(ts_val)
                candles.append({
                    "ts": ts_int,
                    "Open": float(row.get("Open", 0)),
                    "High": float(row.get("High", 0)),
                    "Low": float(row.get("Low", 0)),
                    "Close": float(row.get("Close", 0)),
                    "Volume": float(row.get("Volume", 0)),
                })
        ok(req["id"], candles)
    except Exception as e:
        err(req["id"], str(e))


# ─────────────────────────────────────────────────────────────────────────────
# Dispatch table
# ─────────────────────────────────────────────────────────────────────────────

HANDLERS = {
    "ping": handle_ping,
    "place_order": handle_place_order,
    "modify_order": handle_modify_order,
    "cancel_order": handle_cancel_order,
    "get_orders": handle_get_orders,
    "get_trade_book": handle_get_trade_book,
    "get_positions": handle_get_positions,
    "get_holdings": handle_get_holdings,
    "get_funds": handle_get_funds,
    "get_quotes": handle_get_quotes,
    "get_history": handle_get_history,
}


# ─────────────────────────────────────────────────────────────────────────────
# Main
# ─────────────────────────────────────────────────────────────────────────────

def parse_args():
    p = argparse.ArgumentParser(description="Shioaji bridge daemon")
    p.add_argument("--api-key", required=True, help="永豐 API Key")
    p.add_argument("--secret-key", required=True, help="永豐 Secret Key")
    p.add_argument("--simulation", action="store_true", help="Use simulation mode")
    return p.parse_args()


def main():
    args = parse_args()

    try:
        import shioaji as sj
    except ImportError:
        emit_ready(False, error="shioaji not installed. Run: pip install shioaji")
        sys.exit(1)

    # Login
    try:
        api = sj.Shioaji(simulation=args.simulation)
        accounts = api.login(api_key=args.api_key, secret_key=args.secret_key)
        if not accounts:
            emit_ready(False, error="Login returned no accounts")
            sys.exit(1)
        account_id = str(accounts[0].account_id)
        emit_ready(True, message=f"Logged in as {account_id} (simulation={args.simulation})")
    except Exception as e:
        emit_ready(False, error=f"Login failed: {e}")
        sys.exit(1)

    # Main request loop — read JSON lines from stdin, dispatch, respond on stdout
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError as e:
            emit({"id": -1, "success": False, "error": f"Invalid JSON: {e}"})
            continue

        op = req.get("op", "")
        if op == "shutdown":
            break

        handler = HANDLERS.get(op)
        if handler is None:
            err(req.get("id", -1), f"Unknown operation: {op}")
            continue

        try:
            handler(api, req)
        except Exception as e:
            err(req.get("id", -1), f"Unhandled error in {op}: {e}\n{traceback.format_exc()}")

    # Graceful logout
    try:
        api.logout()
    except Exception:
        pass


if __name__ == "__main__":
    main()
