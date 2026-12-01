// ────────────────────────────────────────────────────────────────────────────
// app.js — Sequenced WebSocket Trading Dashboard Client (Task 11.1)
//
// Implements:
//   - Token authentication on connect (`authenticate`)
//   - Sequenced L2 depth book (`depth_snapshot` + `depth_update` with seq/prev_seq
//     gap detection & automatic `get_snapshot` resync)
//   - Order entry (`place_order`), cancellation (`cancel_order`), modification
//   - Live BBO, recent trades tape, and open orders table
//   - Exponential-backoff reconnect & full state resync on dropped connections
// ────────────────────────────────────────────────────────────────────────────

class TradingDashboard {
  constructor() {
    this.ws = null;
    this.reconnectTimer = null;
    this.reconnectDelayMs = 500;
    this.manualDisconnect = false;

    this.reqCounter = 1;
    this.clientOrderCounter = Date.now() % 100000;

    this.authenticatedUserId = null;
    this.lastDepthSeq = 0;
    this.bids = new Map(); // price -> qty
    this.asks = new Map(); // price -> qty
    this.trades = [];
    this.openOrders = new Map(); // order_id -> order object
    this.selectedSide = "buy";

    this.bindElements();
    this.bindEvents();
    this.renderAll();
  }

  bindElements() {
    this.elWsUrl = document.getElementById("wsUrl");
    this.elToken = document.getElementById("authToken");
    this.elBtnConnect = document.getElementById("btnConnect");
    this.elBtnDrop = document.getElementById("btnSimDrop");
    this.elStatusPill = document.getElementById("connStatus");
    this.elAuthPill = document.getElementById("authStatus");

    this.elBestBid = document.getElementById("bboBid");
    this.elBestAsk = document.getElementById("bboAsk");
    this.elSpread = document.getElementById("bboSpread");
    this.elMid = document.getElementById("bboMid");
    this.elSeq = document.getElementById("depthSeq");

    this.elAsksList = document.getElementById("asksList");
    this.elBidsList = document.getElementById("bidsList");
    this.elSpreadMid = document.getElementById("spreadDividerText");

    this.elTabBuy = document.getElementById("tabBuy");
    this.elTabSell = document.getElementById("tabSell");
    this.elOrderType = document.getElementById("orderType");
    this.elTif = document.getElementById("orderTif");
    this.elPrice = document.getElementById("orderPrice");
    this.elQty = document.getElementById("orderQty");
    this.elBtnSubmit = document.getElementById("btnSubmitOrder");

    this.elTradesBody = document.getElementById("tradesBody");
    this.elOpenOrdersBody = document.getElementById("openOrdersBody");
    this.elEventLog = document.getElementById("eventLog");
  }

  bindEvents() {
    this.elBtnConnect.addEventListener("click", () => {
      if (this.ws && this.ws.readyState === WebSocket.OPEN) {
        this.manualDisconnect = true;
        this.ws.close();
      } else {
        this.manualDisconnect = false;
        this.reconnectDelayMs = 500;
        this.connect();
      }
    });

    this.elBtnDrop.addEventListener("click", () => {
      if (this.ws) {
        this.log("Simulating dropped connection — triggering reconnect & resync...", "err");
        this.manualDisconnect = false;
        this.ws.close();
      }
    });

    this.elTabBuy.addEventListener("click", () => this.setSide("buy"));
    this.elTabSell.addEventListener("click", () => this.setSide("sell"));

    this.elOrderType.addEventListener("change", () => {
      const isMarket = this.elOrderType.value === "market";
      this.elPrice.disabled = isMarket;
      if (isMarket) this.elTif.value = "ioc";
    });

    this.elBtnSubmit.addEventListener("click", () => this.submitOrder());
  }

  setSide(side) {
    this.selectedSide = side;
    this.elTabBuy.className = side === "buy" ? "side-tab active-buy" : "side-tab";
    this.elTabSell.className = side === "sell" ? "side-tab active-sell" : "side-tab";
    this.elBtnSubmit.className = side === "buy" ? "btn-bid" : "btn-ask";
    this.elBtnSubmit.textContent = side === "buy" ? "Place Buy Order" : "Place Sell Order";
  }

  nextReqId(prefix = "ui") {
    return `${prefix}-${this.reqCounter++}`;
  }

  connect() {
    if (this.reconnectTimer) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }

    const url = this.elWsUrl.value.trim();
    this.setConnStatus("connecting", "CONNECTING...");
    this.log(`Connecting to ${url}...`);

    try {
      this.ws = new WebSocket(url);
    } catch (err) {
      this.log(`WebSocket error: ${err.message}`, "err");
      this.scheduleReconnect();
      return;
    }

    this.ws.onopen = () => {
      this.reconnectDelayMs = 500;
      this.setConnStatus("connected", "CONNECTED");
      this.elBtnConnect.textContent = "Disconnect";
      this.log("Connected. Authenticating & subscribing to sequenced feeds...", "ok");

      // Reset local book state prior to snapshot resync
      this.bids.clear();
      this.asks.clear();
      this.lastDepthSeq = 0;

      const token = this.elToken.value.trim();
      if (token) {
        this.send({
          req_id: this.nextReqId("auth"),
          type: "authenticate",
          payload: { token }
        });
      }

      this.send({
        req_id: this.nextReqId("sub"),
        type: "subscribe",
        payload: { channels: ["public.bbo", "public.trades", "public.depth_l2"] }
      });
    };

    this.ws.onmessage = (evt) => {
      try {
        const msg = JSON.parse(evt.data);
        this.handleMessage(msg);
      } catch (e) {
        this.log(`JSON parse error: ${e.message}`, "err");
      }
    };

    this.ws.onclose = () => {
      this.authenticatedUserId = null;
      this.setAuthStatus(false);
      this.elBtnConnect.textContent = "Connect";
      if (!this.manualDisconnect) {
        this.setConnStatus("reconnecting", "RECONNECTING...");
        this.scheduleReconnect();
      } else {
        this.setConnStatus("disconnected", "DISCONNECTED");
      }
    };

    this.ws.onerror = () => {
      this.log("WebSocket transport error", "err");
    };
  }

  scheduleReconnect() {
    if (this.manualDisconnect || this.reconnectTimer) return;
    const delay = this.reconnectDelayMs;
    this.log(`Reconnecting in ${delay} ms...`);
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      this.reconnectDelayMs = Math.min(this.reconnectDelayMs * 2, 5000);
      this.connect();
    }, delay);
  }

  send(obj) {
    if (!this.ws || this.ws.readyState !== WebSocket.OPEN) {
      this.log("Cannot send: WebSocket is not open", "err");
      return false;
    }
    this.ws.send(JSON.stringify(obj));
    return true;
  }

  handleMessage(msg) {
    switch (msg.type) {
      case "authenticated":
        this.authenticatedUserId = msg.payload.user_id;
        this.setAuthStatus(true, this.authenticatedUserId);
        this.log(`Authenticated as User ${this.authenticatedUserId}`, "ok");
        break;

      case "depth_snapshot":
        this.applyDepthSnapshot(msg);
        break;

      case "depth_update":
        this.applyDepthUpdate(msg);
        break;

      case "bbo":
        this.applyBBO(msg.payload);
        break;

      case "trade":
        this.trades.unshift({ ...msg.payload, seq: msg.seq, ts: msg.timestamp });
        if (this.trades.length > 50) this.trades.pop();
        this.renderTrades();
        break;

      case "order_accepted": {
        const p = msg.payload;
        this.openOrders.set(p.order_id, {
          order_id: p.order_id,
          client_order_id: p.client_order_id,
          side: p.side,
          price: p.price,
          quantity: p.quantity,
          remaining_qty: p.quantity,
          status: p.status
        });
        this.renderOpenOrders();
        this.log(`Order #${p.order_id} accepted (${p.side} ${p.quantity} @ ${p.price})`, "ok");
        break;
      }

      case "execution": {
        const p = msg.payload;
        const existing = this.openOrders.get(p.order_id);
        if (p.remaining_qty === 0) {
          this.openOrders.delete(p.order_id);
        } else if (existing) {
          existing.remaining_qty = p.remaining_qty;
          existing.status = p.order_status;
        }
        this.renderOpenOrders();
        this.log(`Fill on #${p.order_id}: ${p.filled_qty} @ ${p.match_price} (rem=${p.remaining_qty})`, "ok");
        break;
      }

      case "order_modified": {
        const p = msg.payload;
        const existing = this.openOrders.get(p.order_id);
        if (existing) {
          existing.price = p.new_price;
          existing.quantity = p.new_quantity;
          existing.remaining_qty = p.new_quantity;
        }
        this.renderOpenOrders();
        this.log(`Order #${p.order_id} modified -> ${p.new_quantity} @ ${p.new_price}`, "ok");
        break;
      }

      case "order_cancelled":
        this.openOrders.delete(msg.payload.order_id);
        this.renderOpenOrders();
        this.log(`Order #${msg.payload.order_id} cancelled`, "ok");
        break;

      case "order_rejected":
      case "cancel_rejected":
      case "error":
        this.log(`${msg.type}: ${msg.error?.code || ""} — ${msg.error?.message || ""}`, "err");
        break;
    }
  }

  applyDepthSnapshot(msg) {
    this.bids.clear();
    this.asks.clear();
    for (const lvl of msg.payload.bids || []) {
      if (lvl.qty > 0) this.bids.set(lvl.price, lvl.qty);
    }
    for (const lvl of msg.payload.asks || []) {
      if (lvl.qty > 0) this.asks.set(lvl.price, lvl.qty);
    }
    this.lastDepthSeq = msg.seq;
    this.elSeq.textContent = `seq ${this.lastDepthSeq}`;
    this.renderDepth();
    this.log(`Synced L2 depth snapshot @ seq=${this.lastDepthSeq}`, "ok");
  }

  applyDepthUpdate(msg) {
    if (msg.seq <= this.lastDepthSeq) return;

    // Sequence gap detection -> request snapshot resync
    if (this.lastDepthSeq !== 0 && msg.prev_seq !== this.lastDepthSeq) {
      this.log(`Depth sequence gap (${this.lastDepthSeq} -> ${msg.prev_seq}); resyncing snapshot...`, "err");
      this.send({
        req_id: this.nextReqId("resync"),
        type: "get_snapshot",
        payload: { channel: "public.depth_l2" }
      });
      return;
    }

    const { side, price, new_qty } = msg.payload;
    const book = side === "buy" ? this.bids : this.asks;
    if (new_qty <= 0) book.delete(price);
    else book.set(price, new_qty);

    this.lastDepthSeq = msg.seq;
    this.elSeq.textContent = `seq ${this.lastDepthSeq}`;
    this.renderDepth();
  }

  applyBBO(p) {
    this.elBestBid.textContent = p.bid_price !== null ? `${p.bid_price} (${p.bid_qty})` : "—";
    this.elBestAsk.textContent = p.ask_price !== null ? `${p.ask_price} (${p.ask_qty})` : "—";
    this.elSpread.textContent = p.spread !== null ? `${p.spread}` : "—";
    this.elMid.textContent = p.mid_price !== null ? `${p.mid_price}` : "—";
  }

  submitOrder() {
    const orderType = this.elOrderType.value;
    const tif = this.elTif.value;
    const price = orderType === "market" ? 0 : parseInt(this.elPrice.value, 10);
    const qty = parseInt(this.elQty.value, 10);

    if (!qty || qty <= 0) {
      this.log("Quantity must be > 0", "err");
      return;
    }
    if (orderType === "limit" && (!price || price <= 0)) {
      this.log("Limit price must be > 0", "err");
      return;
    }

    const clord = ++this.clientOrderCounter;
    this.send({
      req_id: this.nextReqId("ord"),
      type: "place_order",
      payload: {
        client_order_id: clord,
        side: this.selectedSide,
        order_type: orderType,
        time_in_force: tif,
        price,
        quantity: qty
      }
    });
  }

  cancelOrder(orderId) {
    this.send({
      req_id: this.nextReqId("cxl"),
      type: "cancel_order",
      payload: { order_id: orderId }
    });
  }

  renderDepth() {
    const asksSorted = [...this.asks.entries()].sort((a, b) => a[0] - b[0]).slice(0, 12).reverse();
    const bidsSorted = [...this.bids.entries()].sort((a, b) => b[0] - a[0]).slice(0, 12);

    const maxQty = Math.max(
      1,
      ...asksSorted.map(([, q]) => q),
      ...bidsSorted.map(([, q]) => q)
    );

    let askCum = 0;
    const askRows = [];
    for (let i = asksSorted.length - 1; i >= 0; i--) {
      const [p, q] = asksSorted[i];
      askCum += q;
      const pct = ((q / maxQty) * 100).toFixed(1);
      askRows.unshift(
        `<div class="depth-row" onclick="window.dashboard.fillPrice(${p})">
           <div class="depth-bar" style="width:${pct}%;background:var(--ask-bg)"></div>
           <span class="ask-text">${p}</span>
           <span class="col-r">${q}</span>
           <span class="col-r">${askCum}</span>
         </div>`
      );
    }
    this.elAsksList.innerHTML = askRows.join("");

    let bidCum = 0;
    this.elBidsList.innerHTML = bidsSorted.map(([p, q]) => {
      bidCum += q;
      const pct = ((q / maxQty) * 100).toFixed(1);
      return `<div class="depth-row" onclick="window.dashboard.fillPrice(${p})">
                <div class="depth-bar" style="width:${pct}%;background:var(--bid-bg)"></div>
                <span class="bid-text">${p}</span>
                <span class="col-r">${q}</span>
                <span class="col-r">${bidCum}</span>
              </div>`;
    }).join("");

    const bestBid = bidsSorted[0]?.[0];
    const bestAsk = asksSorted[asksSorted.length - 1]?.[0];
    this.elSpreadMid.textContent = (bestBid && bestAsk)
      ? `Spread: ${bestAsk - bestBid}  |  Mid: ${((bestAsk + bestBid) / 2).toFixed(1)}`
      : "Spread: —";
  }

  fillPrice(price) {
    this.elPrice.value = price;
  }

  renderTrades() {
    this.elTradesBody.innerHTML = this.trades.map(t => `
      <tr>
        <td class="${t.aggressor_side === "buy" ? "bid-text" : "ask-text"}">${t.price}</td>
        <td>${t.quantity}</td>
        <td>${t.aggressor_side.toUpperCase()}</td>
        <td>#${t.seq}</td>
      </tr>
    `).join("");
  }

  renderOpenOrders() {
    this.elOpenOrdersBody.innerHTML = [...this.openOrders.values()].map(o => `
      <tr>
        <td>#${o.order_id}</td>
        <td class="${o.side === "buy" ? "bid-text" : "ask-text"}">${o.side.toUpperCase()}</td>
        <td>${o.price}</td>
        <td>${o.remaining_qty} / ${o.quantity}</td>
        <td>${o.status}</td>
        <td>
          <button class="btn-ask btn-sm" onclick="window.dashboard.cancelOrder(${o.order_id})">Cancel</button>
        </td>
      </tr>
    `).join("");
  }

  renderAll() {
    this.renderDepth();
    this.renderTrades();
    this.renderOpenOrders();
  }

  setConnStatus(state, text) {
    const cls = state === "connected" ? "status-connected"
              : state === "reconnecting" ? "status-reconnecting"
              : "status-disconnected";
    this.elStatusPill.className = `status-pill ${cls}`;
    this.elStatusPill.textContent = text;
  }

  setAuthStatus(ok, uid = null) {
    this.elAuthPill.className = `status-pill ${ok ? "status-connected" : "status-disconnected"}`;
    this.elAuthPill.textContent = ok ? `USER ${uid}` : "UNAUTHENTICATED";
  }

  log(msg, level = "") {
    const ts = new Date().toLocaleTimeString();
    const cls = level === "err" ? "log-err" : (level === "ok" ? "log-ok" : "");
    const line = document.createElement("div");
    if (cls) line.className = cls;
    line.textContent = `[${ts}] ${msg}`;
    this.elEventLog.prepend(line);
  }
}

window.addEventListener("DOMContentLoaded", () => {
  window.dashboard = new TradingDashboard();
});
