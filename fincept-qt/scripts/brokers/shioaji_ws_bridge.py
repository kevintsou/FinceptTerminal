"""
shioaji_ws_bridge.py — Real-time quote streaming via Shioaji for FinceptTerminal.

Follows the same stdout JSON protocol as broker_ws_bridge.py so ExchangeService
can treat it identically to other broker streams.

Usage:
  python shioaji_ws_bridge.py --api-key KEY --secret-key SECRET \
      [--simulation] [--symbols 2330:TWSE 2454:TWSE ...]

Output lines (stdout):
  {"type": "status", "connected": true,  "broker": "shioaji", "message": "..."}
  {"type": "tick",   "symbol": "2330", "exchange": "TWSE",
   "ltp": 600.0, "open": 598.0, "high": 602.0, "low": 597.0, "close": 600.0,
   "volume": 12345, "bid": 599.5, "ask": 600.5, "timestamp": 1712345678000}
  {"type": "error",  "broker": "shioaji", "message": "..."}
"""

import argparse
import json
import signal
import sys
import threading
import time


def emit(obj: dict):
    try:
        print(json.dumps(obj, default=str), flush=True)
    except Exception:
        pass


def emit_status(connected: bool, message: str = ""):
    emit({"type": "status", "connected": connected, "broker": "shioaji", "message": message})


def emit_error(message: str):
    emit({"type": "error", "broker": "shioaji", "message": message})


def emit_tick(symbol: str, exchange: str, data: dict):
    emit({
        "type": "tick",
        "symbol": symbol,
        "exchange": exchange,
        "ltp": float(data.get("close", data.get("ltp", 0))),
        "open": float(data.get("open", 0)),
        "high": float(data.get("high", 0)),
        "low": float(data.get("low", 0)),
        "close": float(data.get("close", 0)),
        "volume": float(data.get("total_volume", data.get("volume", 0))),
        "bid": float(data.get("bid_price", 0)),
        "ask": float(data.get("ask_price", 0)),
        "timestamp": int(time.time() * 1000),
    })


def parse_args():
    p = argparse.ArgumentParser(description="Shioaji WebSocket quote bridge")
    p.add_argument("--api-key", required=True)
    p.add_argument("--secret-key", required=True)
    p.add_argument("--simulation", action="store_true")
    p.add_argument("--symbols", nargs="*", default=[],
                   help="Symbols as SYMBOL:EXCHANGE e.g. 2330:TWSE")
    return p.parse_args()


def main():
    args = parse_args()

    try:
        import shioaji as sj
    except ImportError:
        emit_error("shioaji not installed. Run: pip install shioaji")
        sys.exit(1)

    # Parse symbols: "2330:TWSE" → ("2330", "TWSE")
    symbols = []
    for s in (args.symbols or []):
        parts = s.split(":")
        sym = parts[0]
        exch = parts[1] if len(parts) > 1 else "TWSE"
        symbols.append((sym, exch))

    if not symbols:
        emit_error("No symbols provided")
        sys.exit(1)

    # Login
    try:
        api = sj.Shioaji(simulation=args.simulation)
        api.login(api_key=args.api_key, secret_key=args.secret_key)
        emit_status(False, "Logged in, subscribing to quotes...")
    except Exception as e:
        emit_error(f"Login failed: {e}")
        sys.exit(1)

    stop_event = threading.Event()

    # Register tick callback
    @api.on_tick_stk_v1()
    def on_tick(exchange, tick):
        symbol = tick.code if hasattr(tick, "code") else ""
        exch_str = "TWSE" if str(exchange).upper() in ("TSE", "TWSE") else "TPEX"
        emit_tick(symbol, exch_str, {
            "open": float(tick.open) if hasattr(tick, "open") else 0,
            "high": float(tick.high) if hasattr(tick, "high") else 0,
            "low": float(tick.low) if hasattr(tick, "low") else 0,
            "close": float(tick.close) if hasattr(tick, "close") else 0,
            "total_volume": float(tick.total_volume) if hasattr(tick, "total_volume") else 0,
            "bid_price": float(tick.bid_price) if hasattr(tick, "bid_price") else 0,
            "ask_price": float(tick.ask_price) if hasattr(tick, "ask_price") else 0,
        })

    # Subscribe to each symbol
    subscribed = 0
    for sym, exch in symbols:
        exch_key = "TSE" if exch.upper() in ("TWSE", "TSE") else "OTC"
        try:
            if exch_key == "TSE":
                contract = api.Contracts.Stocks.TSE[sym]
            else:
                contract = api.Contracts.Stocks.OTC[sym]
            api.quote.subscribe(contract, quote_type=sj.constant.QuoteType.Tick)
            emit_status(True, f"Subscribed {sym}/{exch}")
            subscribed += 1
        except Exception as e:
            emit_error(f"Subscribe failed for {sym}/{exch}: {e}")

    if subscribed == 0:
        emit_error("No symbols subscribed — exiting")
        api.logout()
        sys.exit(1)

    emit_status(True, f"Streaming {subscribed} symbol(s)")

    # Handle shutdown signals
    def _shutdown(sig, frame):
        stop_event.set()

    try:
        signal.signal(signal.SIGTERM, _shutdown)
        signal.signal(signal.SIGINT, _shutdown)
    except Exception:
        pass

    # Heartbeat loop
    while not stop_event.is_set():
        stop_event.wait(30)
        if not stop_event.is_set():
            emit_status(True, "heartbeat")

    # Cleanup
    try:
        api.logout()
    except Exception:
        pass
    emit_status(False, "disconnected")


if __name__ == "__main__":
    main()
