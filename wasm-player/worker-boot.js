'use strict';
importScripts('vendor/mpeg2core-mt.js');
(async () => {
  const core = await createMpeg2Core({
    locateFile: (p) => 'vendor/' + p,
    mainScriptUrlOrBlob: new URL('vendor/mpeg2core-mt.js', self.location.href).href
  });
  const glue = await import('./glue/pkg/wasm3_glue.js');
  await glue.default();
  glue.worker_main(core);
})();
