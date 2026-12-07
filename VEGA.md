# Fork VEGA (privado)

Cambios sobre USB Cart Mounter 2.1.0 para el pack de Jorge:

- `fs_hook/payload/runtime.c`: switcheo MIG / cartucho virtual. Mientras hay
  cartucho virtual el FS oculta la MIG; al montar se simula "sacar y meter"
  cartucho; la inserción en caliente de la MIG se difiere hasta expulsar el virtual.
- `launcher/`: `ucart-launch.nro`. Lee la ruta del juego del argumento o de
  `<nombre_del_nro>.txt`, expulsa lo que haya, monta el juego y lo lanza.
  Pensado para forwarders en el HOME (estilo SX OS).
- GitHub Actions compila el `.nro` (Actions → artefacto `ucart-launch`).
- El `fs.kip` NO se compila aquí: necesita el FS de la consola, que es privado.
  Se compila en la PC con `fs_hook/build_payload.py --mode virtual --toolchain llvm`.
