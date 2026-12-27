"""A setup file may give a firm one account. Between two setup files on one day it can get a second one.

    python3 tests/shown/two_accounts_one_firm.py

ALPHA of FRMA offers 100 shares. Then the setup file changes: ALPHA is gone and ECHO, also of FRMA, is new. ECHO buys.
NASDAQ-ORDERS.md says of AIQ `W` that orders of one firm do not trade with each other."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parents[1]))
import nasdaq_trade as trade

x = trade.Exchange(False, 1)
try:
    alpha = x.session("ALPHA")
    trade.log_in(x, alpha)
    alpha.enter("S", 100, "AAPL", 5000)
    while not alpha.messages or alpha.messages[-1][1] != "Order Accepted":
        alpha.poll(0.1)
    assert trade.USERS["ALPHA"][2] == "FRMA"
    del trade.USERS["ALPHA"]
    trade.USERS["ECHO"] = 60, "echo", "FRMA"
    x.new_setup()
    echo = x.session("ECHO")
    for _ in range(100):
        try:
            echo.login()
            break
        except (ConnectionError, PermissionError):
            trade.time.sleep(0.05)
    echo.enter("B", 100, "AAPL", 5000)
    for _ in range(20):
        echo.poll(0.1)
    heard = [name for _, name, _ in echo.messages]
    print("ECHO heard:", heard)
    print(x.log())
    assert "Order Executed" not in heard, "two orders of FRMA traded with each other"
finally:
    x.close()
