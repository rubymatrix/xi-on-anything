// --pre-js of the browser build. The render thread (gfx_queue.c) gets the
// page's canvas as an OffscreenCanvas in our own message (web_give_canvas,
// platforms/web/gfx.js). In that worker it becomes Module.canvas and
// Emscripten's "#canvas" target, where Dawn's WebGPU bindings find it. It goes
// in specialHTMLTargets because a worker has no document to look it up in.
// Emscripten's own message handler ignores messages without a cmd.
if (typeof ENVIRONMENT_IS_PTHREAD != 'undefined' && ENVIRONMENT_IS_PTHREAD) {
  self.addEventListener('message', (e) => {
    if (!e.data || !e.data.xiCanvas) return;
    Module['canvas'] = e.data.xiCanvas;
    if (typeof specialHTMLTargets != 'undefined') specialHTMLTargets['#canvas'] = e.data.xiCanvas;
  });
}

// A thread's crash reaches the page as a bare message (Emscripten's "worker sent an error!"); its stack
// goes to the page's log on the 'xi-err' channel.
if (typeof ENVIRONMENT_IS_PTHREAD != 'undefined' && ENVIRONMENT_IS_PTHREAD) {
  self.addEventListener('error', (e) => {
    try { new BroadcastChannel('xi-err').postMessage(String((e.error && e.error.stack) || e.message)); } catch (x) {}
  });
}
