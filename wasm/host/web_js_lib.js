/* Emscripten JS library for Hookshot WASM:
   - Synchronous HTTP / Range fetch for image.bin and romfs files (from Worker threads)
   - Persistent IDBFS save sync notification
   - AudioWorklet shared ring-buffer pointer hook */
mergeInto(LibraryManager.library, {
  web_js_fetch_all: function(urlPtr, dstPtr, cap) {
    var url = UTF8ToString(urlPtr);
    try {
      var xhr = new XMLHttpRequest();
      xhr.open("GET", url, false);
      xhr.withCredentials = true;
      if (typeof Module !== "undefined" && Module.authToken) {
        xhr.setRequestHeader("Authorization", "Bearer " + Module.authToken);
      }
      xhr.responseType = "arraybuffer";
      xhr.send(null);
      if (xhr.status < 200 || xhr.status >= 300 || !xhr.response) {
        return -1;
      }
      var bytes = new Uint8Array(xhr.response);
      var n = bytes.byteLength;
      if (n > Number(cap)) return -1;
      HEAPU8.set(bytes, Number(dstPtr));
      return n;
    } catch (e) {
      return -1;
    }
  },

  web_js_load_romfs_index: function(urlPtr, outPtrPtr, outLenPtr) {
    var url = UTF8ToString(urlPtr);
    try {
      var xhr = new XMLHttpRequest();
      xhr.open("GET", url, false);
      xhr.withCredentials = true;
      if (typeof Module !== "undefined" && Module.authToken) {
        xhr.setRequestHeader("Authorization", "Bearer " + Module.authToken);
      }
      xhr.responseType = "arraybuffer";
      xhr.send(null);
      if (xhr.status < 200 || xhr.status >= 300 || !xhr.response) return 0;
      var bytes = new Uint8Array(xhr.response);
      var ptr = _malloc(bytes.byteLength + 1);
      if (!ptr) return 0;
      HEAPU8.set(bytes, ptr);
      HEAPU8[ptr + bytes.byteLength] = 0;
      setValue(outPtrPtr, ptr, "*");
      setValue(outLenPtr, bytes.byteLength, "i32");
      return 1;
    } catch (e) {
      return 0;
    }
  },

  web_js_romfs_read_range: function(relPtr, offset, dstPtr, size) {
    var rel = UTF8ToString(relPtr);
    var off = Number(offset);
    var len = Number(size);
    if (len <= 0) return 0;
    var encoded = rel.split("/").map(encodeURIComponent).join("/");
    var url = "/romfs/" + encoded;
    try {
      var xhr = new XMLHttpRequest();
      xhr.open("GET", url, false);
      xhr.withCredentials = true;
      if (typeof Module !== "undefined" && Module.authToken) {
        xhr.setRequestHeader("Authorization", "Bearer " + Module.authToken);
      }
      xhr.setRequestHeader("Range", "bytes=" + off + "-" + (off + len - 1));
      xhr.responseType = "arraybuffer";
      xhr.send(null);
      if ((xhr.status !== 206 && xhr.status !== 200) || !xhr.response) {
        return -1;
      }
      var bytes = new Uint8Array(xhr.response);
      var copyLen = Math.min(bytes.byteLength, len);
      HEAPU8.set(bytes.subarray(0, copyLen), Number(dstPtr));
      return copyLen;
    } catch (e) {
      return -1;
    }
  },

  web_js_sync_saves: function() {
    if (typeof Module !== "undefined" && typeof Module.onHookshotSaveSync === "function") {
      try { Module.onHookshotSaveSync(); } catch (e) {}
    }
  },

  web_js_notify_audio: function(ringPtr) {
    if (typeof Module !== "undefined" && typeof Module.onHookshotAudioReady === "function") {
      try { Module.onHookshotAudioReady(Number(ringPtr)); } catch (e) {}
    }
  }
});
