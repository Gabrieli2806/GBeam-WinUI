# GBeam (nombre provisional)

Lo común a todas las apps está en `..\CLAUDE.md`. Aquí solo lo específico de esta.

## Qué hace y en qué estado está

Cliente de streaming de juegos para hosts Sunshine, Apollo y Vibepollo (lo que hace Moonlight), en WinUI 3 con el
diseño de GRemote. Versión 0.1.x, en uso personal de prueba. El nombre no está decidido.

Funciona hoy: equipos e identidad importados del Moonlight instalado (sin emparejar de nuevo), lista de apps con
carátulas, stream H.264/HEVC decodificado en GPU, audio estéreo, teclado y ratón capturados, mandos XInput con
vibración, estadísticas en pantalla y diagnóstico al terminar cada stream.

Falta (por orden): emparejar desde la app (PIN/OTP) y añadir equipos a mano o por descubrimiento; HDR y audio
5.1/7.1; DualSense (giroscopio, gatillos); VSR por el RTX Video SDK y escalado por shader; extras de Apollo/Vibepollo
(pantalla virtual a medida, comandos, portapapeles); bandeja; sección MCP (el siguiente puerto libre de la tabla de `..\CLAUDE.md`, 47891); paquete para la Store.

- `GBeam.Engine`: DLL nativa en C++ (`gbeam_engine.dll`, CMake). `moonlight-common-c` para el protocolo,
  decodificadores de Windows (Media Foundation, sin FFmpeg), procesador de vídeo de Direct3D 11, Opus + WASAPI,
  XInput. Abre su propia ventana sin bordes; la app solo la lanza y lee estadísticas. API en `engine.h`.
- `GBeam.Core` (.NET, sin interfaz): `Hosts\` (API HTTP del host, identidad, importación de Moonlight) y
  `Engine\` (P/Invoke y `StreamRunner`). `engine.h` y `EngineNative.cs` cambian juntos.
- `GBeam.Windows` (WinUI): `Views\` (Equipos, Apps, Streaming, Ajustes), `Services\`, `Strings\{en-us,es}`.
- `GBeam.Cli`: consola de desarrollo para streams de medición con duración fija.
- `third_party\`: `moonlight-common-c` (GPLv3), `mbedtls`, `opus`, clonados de GitHub; no se editan y no van al repo.
- `spike\`: la prueba de viabilidad original y sus resultados (`runs\`). Histórico; no se mantiene.
- Datos en `%LOCALAPPDATA%\GBeam` (`settings.json`, `identity.json`, `app.log`). Con «Guardar cada sesión» (activado
  por defecto) cada stream deja `sessions\<fecha>-<app>\` con `stream.log`, `summary.json` y `frames.csv`; sin ello,
  solo `last-stream.log` y `last-stream.json`. Como app empaquetada, esa carpeta está en realidad bajo
  `%LOCALAPPDATA%\Packages\44733G2806.GBeam_qfx936qwr1vb4\LocalCache\Local\GBeam`.

## Comandos

```powershell
powershell -ExecutionPolicy Bypass -File install-dev.ps1   # compila motor y app, firma, instala y abre (ya no sube la versión: instala AppVersion.N; Ajustes muestra «x.y.z (dev N)»)

dotnet build GBeam.Windows\GBeam.Windows.csproj -c Debug -p:Platform=x64 -r win-x64 -p:GenerateAppxPackageOnBuild=false
dotnet build GBeam.Cli\GBeam.Cli.csproj -c Release -p:Platform=x64
GBeam.Cli\bin\x64\Release\net11.0-windows\gbeam.exe stream --host GaboNow --seconds 15 --windowed
GBeam.Cli\bin\x64\Release\net11.0-windows\gbeam.exe pair --address 192.168.1.20      # muestra el PIN y espera

python tools\make_resw.py GBeam.Windows      # regenera los dos .resw desde la tabla del script
$env:NODE_PATH = '..\GRemote-WinUI\node_modules'; node generate_icons.js   # iconos desde Assets\gbeam.svg
```

Regla de la casa: tras cada cambio, `install-dev.ps1` y decir la versión instalada. No hay pruebas unitarias todavía.

## Cosas a tener en cuenta

- La app usa la biblioteca compartida `G2806.Common` (paquete del feed local `..\packages`): ciclo de vida, registro
  (`app.log`), tema, ajustes (`JsonSettingsStore`), Acerca de, diálogos y textos comunes. La versión es `<AppVersion>`
  del csproj (el `Version` del manifiesto se queda en 1.0.0.0). `GBeam.Core` y `GBeam.Cli` no la referencian.
  El motor lo compila `scripts\Build-Engine.ps1` (lo llama `install-dev.ps1`); un build de la app sin ese paso falla o empaqueta una DLL vieja.
  El idioma de prueba se fuerza con la variable `GBEAM_LANG` (`es`, `en-US`).
- Los textos se editan en la tabla de `tools\make_resw.py`, no en los `.resw`: así las dos lenguas tienen las mismas claves.
- El paquete se firma con el certificado `CN=334A4A5F-…` (publisher de la Store) que ya es de confianza en este equipo (sin aviso de UAC).
- El motor no encola nada: muestra el cuadro decodificado más reciente. En modo «mínima latencia» presenta sin
  esperar al monitor (con desgarro si la pantalla no tiene refresco variable); V-Sync espera al monitor.
- Un stream con duración fija (`MeasureSeconds`, solo desde la consola) no envía teclado ni ratón.
- El host cierra la conexión tras cada respuesta HTTPS y rechaza una sesión TLS reanudada: `AllowTlsResume = false`.
- Lanzar un stream a los 2–3 s de terminar otro puede acabar sin vídeo (error -100): el host aún está cerrando el anterior.
- VSR por la vía del driver (extensión del procesador de vídeo) necesita **Super Resolution** activado en la app de
  NVIDIA y que el driver tenga un perfil para el ejecutable; sin perfil acepta la orden y no hace nada. Comprobado el
  2026-11-25 lanzando la misma prueba como `vlc.exe` (`spike\runs\vsr4-on-as-vlc`). La app no puede depender de eso:
  la vía para terceros es el RTX Video SDK (NGX), pendiente.
- HEVC y AV1 dependen de las extensiones de vídeo de la Store instaladas en el cliente.
- El emparejamiento con PIN (`GBeam.Core\Hosts\Pairing.cs`) solo está comprobado hasta el primer paso (el host acepta
  la petición y espera el PIN); el intercambio completo necesita a alguien escribiendo el PIN en el host.
- `frames.csv`: `arrival_ms` es el tiempo desde el cuadro anterior; `queue_ms` y `pending`, lo que esperó antes de
  decodificarse; `render_ms`, de decodificado a presentado; `client_total_ms`, de recibido completo a presentado.
- El motor enlaza `moonlight-common-c`: la app, si se publica, tiene que ser GPLv3.
