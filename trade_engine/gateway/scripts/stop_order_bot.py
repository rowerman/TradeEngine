#!/usr/bin/env python3
"""独立进程止损条件单服务；只通过公开网关协议接入。"""

from __future__ import annotations

import argparse
import json
import sys
import time
from dataclasses import asdict
from typing import Any

from mock_client import MarketDataClient, OrderClient


def condition_met(price: int, condition: str, stop_price: int) -> bool:
    return price >= stop_price if condition == "above" else price <= stop_price


def source_price(
    market: MarketDataClient, trigger_source: str
) -> int | None:
    if trigger_source == "trade":
        return market.last_trade_price
    if trigger_source == "best-bid":
        return market.best_bid()
    return market.best_ask()


def wait_for_trigger(
    market: MarketDataClient,
    *,
    trigger_source: str,
    condition: str,
    stop_price: int,
    timeout: float,
) -> tuple[int, int]:
    deadline = time.monotonic() + timeout
    initial_price = source_price(market, trigger_source)
    if initial_price is not None and condition_met(
        initial_price, condition, stop_price
    ):
        return market.last_sequence, initial_price

    while time.monotonic() < deadline:
        remaining = max(0.0, deadline - time.monotonic())
        for message in market.poll(min(0.2, remaining)):
            price = source_price(market, trigger_source)
            if price is not None and condition_met(price, condition, stop_price):
                return message.sequence, price
    raise TimeoutError("等待条件价格触发超时")


def submit_triggered_order(
    args: argparse.Namespace, trigger_price: int
) -> dict[str, Any]:
    client = OrderClient(
        args.order_host,
        args.order_port,
        args.session_id,
        args.username,
        args.password,
        args.timeout,
    )
    try:
        client.logon()
        if args.order_type == "market":
            client.submit_market(
                request_id=args.request_id,
                account_id=args.account_id,
                symbol_id=args.symbol_id,
                side=args.side,
                qty=args.qty,
                client_order_id=args.client_order_id,
            )
        else:
            price = args.price if args.price is not None else trigger_price
            client.submit_limit(
                request_id=args.request_id,
                account_id=args.account_id,
                symbol_id=args.symbol_id,
                side=args.side,
                price=price,
                qty=args.qty,
                client_order_id=args.client_order_id,
            )
        reports = client.wait_exec(
            args.request_id, {"fill"}, args.timeout
        )
        fill = next(
            message
            for message in reports
            if message.kind == "exec_report"
            and message.fields["request_id"] == args.request_id
            and message.fields["exec_type"] == "fill"
        )
        return {
            "reports": [asdict(message) for message in reports],
            "order_id": fill.fields["order_id"],
            "trade_id": fill.fields["trade_id"],
            "fill": asdict(fill),
        }
    finally:
        client.close()


def run(args: argparse.Namespace) -> dict[str, Any]:
    market = MarketDataClient(
        group=args.multicast_group,
        port=args.multicast_port,
        interface=args.multicast_interface,
        tcp_host=args.market_host,
        tcp_port=args.market_tcp_port,
        timeout=args.timeout,
    )
    try:
        snapshot = market.start(args.symbol_id)
        print(
            json.dumps(
                {
                    "event": "ready",
                    "symbol_id": args.symbol_id,
                    "snapshot_id": snapshot.fields["snapshot_id"],
                    "last_incremental_sequence": snapshot.fields[
                        "last_incremental_sequence"
                    ],
                },
                separators=(",", ":"),
            ),
            flush=True,
        )
        trigger_sequence, trigger_price = wait_for_trigger(
            market,
            trigger_source=args.trigger_source,
            condition=args.trigger_condition,
            stop_price=args.stop_price,
            timeout=args.timeout,
        )
    finally:
        market.close()

    result = submit_triggered_order(args, trigger_price)
    return {
        "status": "ok",
        "trigger_source": args.trigger_source,
        "trigger_sequence": trigger_sequence,
        "trigger_price": trigger_price,
        "order_id": result["order_id"],
        "trade_id": result["trade_id"],
        "reports": result["reports"],
        "fill": result["fill"],
    }


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="TradeEngine 外挂止损条件单")
    parser.add_argument("--multicast-group", default="239.255.42.1")
    parser.add_argument("--multicast-port", type=int, required=True)
    parser.add_argument("--multicast-interface", default="127.0.0.1")
    parser.add_argument("--market-host", default="127.0.0.1")
    parser.add_argument("--market-tcp-port", type=int, required=True)
    parser.add_argument("--symbol-id", type=int, default=1)
    parser.add_argument(
        "--trigger-source",
        choices=("trade", "best-bid", "best-ask"),
        default="trade",
    )
    parser.add_argument(
        "--trigger-condition", choices=("above", "below"), default="above"
    )
    parser.add_argument("--stop-price", type=int, required=True)
    parser.add_argument("--order-host", default="127.0.0.1")
    parser.add_argument("--order-port", type=int, required=True)
    parser.add_argument("--session-id", type=int, required=True)
    parser.add_argument("--username", default="trader")
    parser.add_argument("--password", default="secret")
    parser.add_argument("--account-id", type=int, required=True)
    parser.add_argument("--side", choices=("buy", "sell"), default="buy")
    parser.add_argument(
        "--order-type", choices=("limit", "market"), default="limit"
    )
    parser.add_argument("--price", type=int)
    parser.add_argument("--qty", type=int, required=True)
    parser.add_argument("--request-id", type=int, default=int(time.time_ns()))
    parser.add_argument("--client-order-id", default="stop-order")
    parser.add_argument("--timeout", type=float, default=10.0)
    return parser


def main() -> int:
    args = build_parser().parse_args()
    try:
        result = run(args)
    except Exception as error:
        print(json.dumps({"status": "error", "error": str(error)}), file=sys.stderr)
        return 1
    print(json.dumps(result, separators=(",", ":")))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
