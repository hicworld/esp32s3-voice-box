(() => {
  "use strict";

  const pending = new Map();
  const boxAddress = BoxNative.getAddress();
  const pageId = Array.from(crypto.getRandomValues(new Uint8Array(12)),
    value => value.toString(16).padStart(2, "0")).join("");
  let nextId = 0;

  window.onBoxHttpResult = (id, status, body) => {
    const request = pending.get(id);
    if (!request) return;
    pending.delete(id);
    request.cleanup();
    request.resolve(new Response(body, {
      status,
      headers: {"Content-Type": "application/json"}
    }));
  };

  window.fetch = (path, options = {}) => {
    const method = options.method || "GET";
    if ((path !== "/api/state" || method !== "GET") &&
        (path !== "/api/control" || method !== "POST")) {
      return Promise.reject(new TypeError("控制台只访问变声盒接口"));
    }
    return new Promise((resolve, reject) => {
      const id = pageId + "-" + (++nextId);
      const signal = options.signal;
      const abort = () => {
        pending.delete(id);
        cleanup();
        reject(new DOMException("设备响应超时", "AbortError"));
      };
      const cleanup = () => signal?.removeEventListener("abort", abort);
      if (signal?.aborted) {
        abort();
        return;
      }
      pending.set(id, {resolve, cleanup});
      signal?.addEventListener("abort", abort, {once: true});
      try {
        BoxNative.request(method, options.body || "", id, boxAddress);
      } catch (error) {
        pending.delete(id);
        cleanup();
        reject(error);
      }
    });
  };
})();
