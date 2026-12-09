# Reporte de Cambios y Diagnóstico del Proyecto OceanTriRecomp

Este documento resume las modificaciones realizadas, la resolución de errores de compilación/sincronización, la integración de Swappy (Android Frame Pacing) y los experimentos probados para el remate del giro del martillo (*Hammer Spin Finisher Swing*).

---

## 1. Cambios Efectivos y Exitosos (Solucionados)

### A. Corrección de Error de Sincronización Gradle / CMake
- **Problema**: Incompatibilidad de versión de CMake entre `runtime/CMakeLists.txt` (requería `VERSION 3.25`) y `app/build.gradle` (especificaba `version '3.22.1+'`).
- **Solución**: Se actualizó `externalNativeBuild.cmake.version` a `'3.28.0'` en [app/build.gradle](file:///mnt/juegos_sdb2/ocean%20tri%20code/app/build.gradle).
- **Resultado**: Gradle Sync y la compilación nativa (`app:assembleDebug`) pasaron a ejecutarse sin errores.

### B. Restauración del Mapa de Funciones para Recompilación Nativa
- **Problema**: La herramienta de traducción y despacho nativo (`emit-build-shards`) fallaba en CMake al no encontrar el archivo `build/MAP.txt`, evitando que los cambios en C++/Assembly recompilado se incluyeran en el APK final.
- **Solución**: Se restauró la carpeta `build/` y el archivo [MAP.txt](file:///mnt/juegos_sdb2/ocean%20tri%20code/build/MAP.txt).
- **Resultado**: CMake logró regenerar el grafo de despacho nativo correctamente y compilar las funciones actualizadas.

### C. Integración y Configuración de Swappy (Android Frame Pacing)
- **Propósito**: Sincronización de fotogramas mediante la librería oficial de Android Frame Pacing (`SwappyGL`) para eliminar tirones de imagen (*stuttering*) y alinear la presentación OpenGL ES con la frecuencia de refresco de la pantalla (*VSync*).
- **Detalles técnicos**:
  - Implementado en [runtime/src/swappy_glue.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/swappy_glue.cpp) e incluido en la compilación nativa vía [runtime/CMakeLists.txt](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/CMakeLists.txt) con la definición `-DMH3_USE_SWAPPY=1`.
  - Vinculado con la librería estática `libswappy_static.a` para la arquitectura `arm64-v8a` ubicada en `third_party/games-frame-pacing/prefab/modules/swappy_static`.
  - Sustituye la llamada genérica `SDL_GL_SwapWindow` por `SwappyGL_swap` vinculada a la actividad JNI/EGL.
  - Permite desactivación dinámica si se asigna la variable de entorno `MH3_SWAPPY=0`.

---

## 2. Cambios Intentados para el Martillo (No Efectivos / Revertidos)

Se investigó el problema donde el cazador, al soltar la carga de nivel 3 en movimiento con el martillo (ataque en giro / *Spin*), no ejecutaba el golpe final (*Finisher Swing*) al presionar el botón de ataque.

### Experimento 1: Habilitación explícita de `plw + 617` (Flag de lista de acciones)
- **Hipótesis**: La bandera de evaluación de acciones (`plw + 617` / offset `0x269`) estaba en `0` durante la animación del giro, ignorando la entrada del botón.
- **Cambio realizado**: Se forzó `Memory::Write8(plw + 617, 1)` y la asignación continua de la tabla `0x805CA308` (`k.list`) dentro de `Spin`.
- **Resultado**: No resolvió el remate del giro. Cambios revertidos.

### Experimento 2: Intercepción de Hipótesis A (Disparo nativo mediante `NextAction`)
- **Hipótesis**: Interceptar directamente las entradas del botón de ataque (`MH3_CL_X` / `MH3_CL_A` / `MH3_CL_R`) a partir de la vuelta permitida en `SpinPort` y llamar a `NextAction` (`0x80275B28`) con la ID de acción `38` (*Golf Swing*).
- **Cambio realizado**: Se añadió la verificación directa de los bits de entrada en `padPressed` / `padHeld` / `cmdBits` dentro de `SpinPort`.
- **Resultado**: No funcionó en la práctica. Cambios revertidos a solicitud del usuario.

### Experimento 3: Inyección de Hipótesis 2 (Bit de Comando Especial `pad + 126` / Bit 12)
- **Hipótesis**: La ROM de Wii requiere la combinación exacta de Mando Clásico `0x0120` (R + X/Y) para activar la bandera `pad + 126 & 0x08`, la cual genera el Bit de Comando 12 (`plw + kCommandBits`).
- **Cambio realizado**: En `ButtonHold` (`0x8026AB00`), al detectar el giro del martillo y la pulsación de ataque, se forzó la escritura de `0x08` en `pad + 126` y del Bit 12 en `plw + kCommandBits`.
- **Resultado**: Tampoco produjo el remate en el juego. Cambios revertidos a su estado original limpio.

---

## 3. Hallazgos Técnicos y Análisis de Diagnóstico

Tras inspeccionar el ejecutable de la ROM (`main.dol`), las funciones desensambladas y la memoria RAM del guardado de Dolphin (`martillo.sav`):

1. **Estructura del Giro (`FieldActionSpin1103` / `func_8028563C.cpp`)**:
   - Durante las vueltas 1 y 2 (`p.Timer() < 2`), el juego utiliza la tabla de acciones `0x805CA2DC` (`k.list0`), la cual no incluye la cancelación por ataque.
   - A partir de la vuelta 3 (`p.Timer() >= 2`), el juego cambia a la tabla `0x805CA308` (`k.list`).

2. **Generación de Comandos para el Remate (`func_8026CCE0.cpp` y `func_8026BFFC.cpp`)**:
   - `PlClassicCommands` (`0x8026BFFC`) busca la combinación de botones `288` (`0x0120`), activando el bit `8` en `pad + 126`.
   - `func_8026CCE0` procesa `pad + 126` e inserta el Bit de Comando 12 en `kCommandBits`.

---

## 4. Causa Raíz Exacta y Solución Definitiva (Martillo y Lanza)

### A. Por qué ningún cambio previo en C++ surtía efecto en el APK (`pickFirsts` + `libmain.so` obsoleto)
- **Causa**: En [app/build.gradle](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/app/build.gradle), `jniLibs.srcDirs = ['../packaging/android/jniLibs']` incluía una copia precompilada antigua de `packaging/android/jniLibs/arm64-v8a/libmain.so` (del 2 de noviembre a las 17:07) junto con la regla `pickFirsts += ['**/libmain.so', '**/libpng16.so']`. Al empaquetar el APK, Gradle descartaba el `libmain.so` recién compilado por CMake y metía siempre el binario obsoleto del 2 de noviembre.
- **Además**, ese binario del 2 de noviembre fue compilado cuando [`Spin`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/field_player_actions.cpp#L1982-L2047) tenía `game.Call<0x8027714C>({plw, k.list, 0})` al inicio de `case 1` (ejecutándose en **todos los frames** del giro), lo cual invocaba `memset(plw + 802, 0, 48)` en cada fotograma y borraba inmediatamente el buffer del botón de ataque (`plw + 802`).
- **Solución**: Se eliminó `packaging/android/jniLibs/arm64-v8a/libmain.so` y se quitó `'**/libmain.so'` de `pickFirsts` en [app/build.gradle](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/app/build.gradle#L78).

### B. Tres Causas del Fallo del Remate del Giro del Martillo (*Spin Finisher Swing*) a 60 FPS
En `main.dol` (`_data.bin`), las 4 tablas del giro del martillo son:
- **Tierra (`1103`)**:
  - `k.list0 = 0x805CA2DC` (vueltas 1–2, golpe lateral temprano): `act = 20, +4 = 0x1000, +6 = 0x0019, bit = 2, win = 44..44, buf = 999`.
  - `k.list  = 0x805CA308` (vueltas 3+, *Golf Swing*): `act = 19, +4 = 0x1000, +6 = 0x0019, bit = 2, win = 44..44, buf = 999`.
- **Agua (`1162`)**:
  - `k.list0 = 0x805CA414` (vueltas 1–2): `act = 51, +4 = 0x1080, +6 = 0x0019, bit = 2, win = 44..44, buf = 999`.
  - `k.list  = 0x805CA440` (vueltas 3+): `act = 52, +4 = 0x1080, +6 = 0x0019, bit = 2, win = 44..44, buf = 999`.

1. **Bug en [`Spin`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/field_player_actions.cpp#L1982-L2047) ([runtime/src/field_player_actions.cpp](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/field_player_actions.cpp))**:
   - En `case 0` se asignaba `k.list` en lugar de `k.list0`, y en `case 1` se llamaba a `0x8027714C` en cada frame (borrando `plw + 802 = 0` continuamente) en vez de cambiar de `k.list0` a `k.list` únicamente cuando `p.Timer() == 2` en el frame 44.
   - **Solución**: En `case 0` se inicializa `game.Call<0x8027714C>({plw, k.list0, 0})`, se eliminó la llamada por frame en `case 1`, y al cruzar el frame 44 se cambia a `k.list` exactamente una sola vez (`else if (p.Timer() == 2) game.Call<0x8027714C>({plw, k.list, 0});`), evitando borrar el buffer en las vueltas 3, 4 y 5.
2. **Zona muerta de entrada en frames `44.1 .. 60.0` del bucle de giro ([`FrameCheck`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/mhchar_motion.cpp#L553-L561))**:
   - En `func_802629A4` (`ComboTable`), la ventana de buffer llama a `FrameCheck(plw, mode=7, f1 = 44.0 - 999.0 = -955.0, f2 = 44.0)`. Como `FrameCheck` evaluaba `reached >= -955.0 && reached <= 44.0`, cualquier pulsación de `X` realizada entre el frame `44.1` y el frame `60.0` de cada vuelta devolvía `0` y era ignorada por completo.
   - **Solución**: En [`FrameCheck`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/mhchar_motion.cpp#L553-L561) (`case 3: case 7:`), cuando `frame < -500.0` (exclusivo de `buf = 999`), se evalúa `reached >= frame`, permitiendo almacenar en buffer la pulsación de `X` durante los 60 frames completos de cada vuelta.
3. **Ventana de ancho cero (`win = 44..44`) a 60 FPS ([`FrameCheck`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/mhchar_motion.cpp#L553-L561))**:
   - Las 4 entradas del giro del martillo son las **únicas** de todo el juego con `w0 == w1` (`44.0 .. 44.0`). Evaluar `reached >= 44.0 && reached <= 44.0` exige igualdad exacta en coma flotante (`reached == 44.0`), que puede saltarse con medios pasos (`GameStep::Scale() = 0.5`).
   - **Solución**: Cuando `frame == end` en `case 3: case 7:`, se acepta tanto la coincidencia exacta como el cruce del fotograma en ese paso: `(from < frame && reached >= frame) || (reached >= frame && reached <= end)`.

### C. Causa Raíz y Solución del Combo de Lanza (Avance en Guardia $\rightarrow$ Golpe de Escudo)
- **Causa**: Las tablas de Avance en Guardia (`0x805CCF70` en tierra y `0x805CDE50` bajo el agua) requieren el **`bit 7`** de comando (`plw + 356 & 0x80`) para ejecutar el Golpe de Escudo (`Shield Bash`). En `func_8026CCE0`, el esquema Wiimote+Nunchuk (`loc_8026E4CC`) activa simultáneamente el `bit 14` y el `bit 7`, pero el Mando Clásico / Controles Táctiles (`loc_8026E080` y `loc_8026E168`), al presionar `X` manteniendo inclinado el stick izquierdo, activaba únicamente el `bit 14` (`plw + 357 & 0x40`) y saltaba el `bit 7`. Como el Avance en Guardia exige mantener el stick hacia adelante (`R + Adelante + X`), presionar `X` sin soltar el stick nunca encendía el `bit 7`.
- **Solución**: En [`MH3_ComboTable`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/field_player_actions.cpp#L3860-L3876), cuando el arma activa es Lanza (`Memory::Read8(plw + 9) == 3`) y está activo el `bit 14` (`Memory::Read8(plw + 357) & 0x40`), se propaga también el `bit 7` (`Memory::Write8(plw + 356, Memory::Read8(plw + 356) | 0x80)`), igualando el comportamiento de Wiimote+Nunchuk sin alterar otros ataques.

---

## 5. Cambios Implementados desde la Versión 1.5 a la Versión 1.6

Esta sección detalla todas las mejoras, correcciones críticas y nuevas funciones incorporadas en la transición de la versión **1.5** a la **1.6** oficial:

### 5.1. Teclado Virtual y Sistema de Chat en Android
- **Corrección de Autocompletado y Borrado de Palabras (Gboard)**:
  - **Problema**: Al utilizar el teclado virtual en Android, escribir una frase y autocompletar o sustituir una palabra sugerida borraba partes de las palabras anteriores (por ejemplo, al escribir *"tengo varias cosas que arreglar"*, autocompletar *"arreglar"* provocaba que el texto terminara en *"variasarreglar"* o se eliminara el inicio de la oración).
  - **Causa raíz**: En [`SDLInputConnection.java`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/packaging/android/src/org/libsdl/app/SDLInputConnection.java), el método `deleteSurroundingText` ejecutaba un bucle enviando pulsaciones manuales de retroceso (`\b`), y a continuación llamaba a `updateText()`, el cual calculaba la diferencia de texto y volvía a emitir otra serie idéntica de retrocesos. Esto duplicaba (`2 × N`) las pulsaciones de retroceso recibidas por el motor del juego.
  - **Solución**: Se eliminó la duplicación del bucle cuando existe contenido editable, dejando que `updateText()` calcule y emita con precisión matemática la diferencia de caracteres. Adicionalmente, se implementó el método `reset()` en [`SDLInputConnection.java`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/packaging/android/src/org/libsdl/app/SDLInputConnection.java) y [`SDLDummyEdit.java`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/packaging/android/src/org/libsdl/app/SDLDummyEdit.java) para purgar cualquier texto en búfer al mostrar u ocultar el teclado.
- **Límite Estricto de 30 Caracteres en el Chat**:
  - Se estableció un límite de 30 caracteres en la entrada de texto del chat multijugador para evitar desbordamientos visuales fuera del cuadro de diálogo.
- **Envío con Tecla Enter / Return**:
  - Se añadió la captura directa del evento de teclado `KEYCODE_ENTER` en el teclado táctil para enviar el mensaje inmediatamente sin necesidad de tocar botones adicionales.

---

### 5.2. Sistema de Cámara y Minijuego de Agarre de Monstruos
- **Corrección del Zoom Trabado en Forcejeo (Monster Pin / Rathian)**:
  - **Problema**: Al ser atrapado por la Rathian (u otros monstruos grandes) se inicia un minijuego de escape donde la cámara realiza un zoom cerrado dramático. Al liberarse del forcejeo, la cámara no restauraba la distancia ni el campo de visión (FOV), quedando permanentemente con el zoom aplicado.
  - **Solución**: En [`camera_orbit.cpp`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/camera_orbit.cpp), se añadió la detección del fin del estado de agarre/escape y la restauración inmediata de la distancia orbital y FOV estándar del cazador.
- **Cámara Táctil Libre sin Joystick Virtual Invasivo**:
  - Se preservó y optimizó la funcionalidad de control de cámara táctil arrastrando con el dedo en la mitad derecha de la pantalla, manteniendo oculto el joystick derecho virtual para ofrecer una pantalla de juego limpia.

---

### 5.3. Rediseño del Modo Multijugador y Conexión Comunitaria
- **Retiro del Modo Local Experimental / Servidor Embebido**:
  - Tras analizar y probar la integración de servidores locales/anfitrión (NAS y PAT embebidos), se procedió a desactivar y retirar todo el backend de hosting local para evitar conflictos de desincronización, saturación de puertos y fallos de estabilidad con los servidores oficiales de la comunidad.
- **Estabilidad y Optimización con `mh3sp.com`**:
  - La configuración de red apunta de forma predeterminada, limpia y directa a `mh3sp.com`, con soporte completo de TLS/SSL, certificados CA de la comunidad y resolución DNS para entrar a la Ciudad (Loc Lac), tablón de anuncios, eventos rotativos y misiones multijugador.
- **Pestaña Online Simplificada**:
  - En [`touch_controls.cpp`](file:///var/mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/touch_controls.cpp), la pestaña de Red se redujo a dos opciones claras:
    - `🌐 Comunidad MH3SP (mh3sp.com)` (Activado por defecto).
    - `🚫 Desconectado (Aldea de Moga)` (Modo individual sin uso de red ni batería).
    - Botón de guardado y reinicio automático con un toque para aplicar cualquier cambio de certificados y sockets de red.

---

### 5.4. Interfaz de Configuración y Navegación (UI/UX)
- **Diseño de Tarjetas Modernas (`DrawModernCard`)**:
  - Sustitución de listas planas por un diseño moderno de tarjetas con bordes redondeados, títulos destacados, subtítulos explicativos y colores temáticos.
- **Desplazamiento Suave con Inercia Cinemática**:
  - Se incorporó soporte de scroll táctil vertical con inercia para navegar de manera fluida y cómoda por las pestañas de Controles, Skins, Partidas, Idioma y Red.

---

### 5.5. Personalización Visual con Skins de Botones (.PNG)
- **Explorador y Selector de Texturas PNG**:
  - Se implementó un explorador visual de archivos integrado en el menú para seleccionar texturas personalizadas desde el almacenamiento del dispositivo o PC (compatible con packs como *Zax MHXX Theme Citra MMJ*).
  - Posibilidad de personalizar botones de forma individual o aplicar conjuntos temáticos completos a los controles en pantalla.

---

### 5.6. Asignación y Reasignación de Botones para Mando (Gamepad Mapping)
- **Mapeo Personalizado para Controles Físicos**:
  - Se añadió una pantalla dedicada en el menú de Controles para remapear las funciones del juego a cualquier mando conectado por Bluetooth o cable USB (permitiendo, por ejemplo, asignar el botón físico X al botón A del juego o intercambiar disposiciones de mando según la preferencia del jugador).

---

### 5.7. Gestor de Guardado y Compatibilidad con Dolphin (Save Manager)
- **Exportación e Importación de Partidas**:
  - Herramienta para exportar el archivo de guardado de la memoria interna de Wii NAND directamente a la carpeta pública `/Download/MH3_Saves`.
  - Capacidad de importar partidas guardadas provenientes del emulador Dolphin, creando automáticamente copias de respaldo de seguridad (*safety backups*) antes de sobrescribir cualquier dato.

---

### 5.8. Empaquetado Oficial, Firma Digital y Versión 1.6
- **Android (`OceanTriRecomp-Android-v1.6-arm64.apk`)**:
  - `versionCode` actualizado a `8`.
  - `versionName` actualizado a `'1.6'`.
  - Firmado digitalmente mediante `oceantri.keystore` con el esquema de firma APK v3 de Android.
- **Linux (`OceanTriRecomp-Linux-v1.6-x86_64.AppImage`)**:
  - Compilado nativamente con despacho de 1677 funciones y empaquetado como AppImage portable v1.6 para sistemas Linux x86_64.
- **Archivos Disponibles en**: `/var/mnt/juegos_sdb2/OceanTriRecomp Alpha 1.3/`.

---

### 5.9. Control del Modo Puntero con Pantalla Táctil y Joystick Derecho (Pointer Controls)
- **Activación en Opciones del Juego (Puntero: Modo 2)**:
  - En las opciones del juego, al seleccionar el Modo 2 de puntero (diseñado para Mando Clásico / Pro Controller), el puntero en pantalla se activa al mantener presionado el botón **B**.
- **Control Directo con la Pantalla Táctil**:
  - Se implementó un mapeo de coordenadas entre la ventana y la resolución virtual del juego (`WindowToGameCoords`), adaptándose a cualquier relación de aspecto (16:9, Pantalla Completa o 4:3).
  - Al tocar o deslizar el dedo por la pantalla, el puntero sigue la posición del dedo con total precisión.
  - Soporta uso con un solo pulgar (deslizando desde el botón virtual B) o multitáctil (manteniendo B y apuntando con otro dedo).
- **Control con Joystick Derecho en Mandos Físicos**:
  - Al jugar con mando conectado (Bluetooth / USB), el joystick analógico derecho mueve el puntero de forma suave y precisa con curva de aceleración analógica.
- **Supresión de Cámara Libre durante el Apuntado**:
  - Mientras el puntero está activo, las entradas del stick derecho y los deslizamientos táctiles se reservan para el cursor, evitando giros o rotaciones involuntarias de la cámara del cazador.
- **Soporte de Ratón en Linux / PC**:
  - En la versión de Linux, mover el ratón mientras se mantiene presionado el botón asignado a B desplaza el puntero sin rotar la cámara.

---

### 5.10. Restauración de FOV y Distancia de Cámara tras Agarre de Monstruos
- **Problema**:
  - Al ser inmovilizado o atrapado por monstruos (ej. Rathian, Deviljho), la cinemática de agarre reducía el campo de visión (FOV) a 45° y acercaba la cámara. Al liberarse o escapar del agarre, la cámara permanecía atascada en zoom cerrado y con una distancia anómala.
- **Causa Raíz**:
  - `func_802B8ED0` forzaba la cámara a modo especial sin restablecer la distancia configurada por el jugador ni el FOV por defecto de la versión PAL (`55.0f`). Al terminar el agarre, `field_camera.cpp` intentaba restaurar el estado previo usando una copia de seguridad estancada.
- **Solución Implementada**:
  - En [runtime/src/field_camera.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/field_camera.cpp), al detectar la transición de salida del agarre (`wasPlaced && !placed`), se lee dinámicamente el FOV por defecto de la ROM (`0x8079C9A8`, `55.0f`), restaurando `kFovA` y `kFovB`.
  - Se consulta la distancia de cámara preferida del usuario mediante `OptionConfig(pl, 11)` y se recalculan las filas de altura/distancia (`kRow` y `kDistance`), devolviendo la cámara a su posición y perspectiva natural de forma instantánea.

---

### 5.11. Corrección de Lanzamiento de Objetos Arrojadizos (Bolas de Pintura, Bombas de Luz, etc.)
- **Problema**:
  - Ocasionalmente, al arrojar objetos (bolas de pintura, bombas sónicas, bombas de luz), se reproducía la animación completa del cazador pero el proyectil no se generaba y el objeto no se descontaba del inventario.
- **Causa Raíz**:
  - El sistema de detección de fotogramas de animación en modo 0 (`FrameCheck` en `mhchar_motion.cpp`) utilizaba una ventana fija de 64 entradas con colisiones de hash que desalojaba entidades activas.
  - Además, la validación temporal exigía una coincidencia estricta de punto flotante (`1e-6`), por lo que ante caídas de fotogramas o variaciones del tiempo delta (`dt`), el fotograma de disparo caía en un hueco no evaluado.
- **Solución Implementada**:
  - En [runtime/src/mhchar_motion.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/mhchar_motion.cpp), se migró el almacenamiento a una tabla asociativa dinámica `std::unordered_map<uint32_t, AheadWindow>` indexada por la dirección de memoria de cada entidad, eliminando cualquier colisión.
  - Se flexibilizó la ventana temporal a un intervalo proporcional al delta time `(step - last.step) <= 2.0 * max(0.01, dt)`.
  - Se añadió una cláusula de salvaguarda para el modo 0: si el intervalo del fotograma de disparo fue sobrepasado por un salto de fotogramas menor a 5 frames, se dispara el evento garantizando que ningún objeto arrojadizo o efecto de acción se pierda.

---

### 5.12. Estabilidad de Audio en Android y Compatibilidad con Auriculares Bluetooth (Issue #16)
- **Problema**:
  - En diversos dispositivos Android y especialmente al utilizar auriculares inalámbricos Bluetooth (A2DP), se producían chasquidos, sonido robótico o tartamudeo continuo del audio.
- **Causa Raíz**:
  - El tamaño del búfer de audio configurado en SDL3 era de tan solo 384 muestras (~8-12 ms), insuficiente para absorber la latencia y fluctuaciones de empaquetado del subsistema AAudio/Bluetooth en Android.
  - La desconexión o reconexión de dispositivos de audio durante la partida provocaba bloqueo del flujo de audio.
- **Solución Implementada**:
  - En [runtime/src/audio_output.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/audio_output.cpp), se incrementó el tamaño del búfer nativo en Android a `1024` muestras (~32 ms) mediante `SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024")`, manteniendo 512 muestras en sistemas de escritorio.
  - Se añadieron escuchadores de ciclo de vida para `SDL_EVENT_AUDIO_DEVICE_ADDED` y `SDL_EVENT_AUDIO_DEVICE_REMOVED`, activando una reapertura en segundo plano (`ReopenIfStalled`) para gestionar cambios de salida (altavoz a auriculares y viceversa) sin interrupciones ni distorsión.

---

### 5.13. Corrección Visual de Armadura de Lava y Ablandamiento del Agnaktor
- **Problema**:
  - Al sumergirse en la lava, el Agnaktor se ablandaba mecánicamente pero su modelo 3D permanecía visualmente con el aspecto apagado y endurecido, sin mostrar el brillo ígneo ni el cambio de color de su cuerpo.
- **Causa Raíz**:
  - Las escrituras en tiempo real de los materiales vivos (offset `r31 + 825..827` para el brillo de lava en el material 6, y materiales 0 a 3 para las texturas de ablandamiento) se realizaban a través de `WritableNativeLiveMaterialBlock`, pero este bloque no incrementaba el contador de versión `live_version`. Como resultado, los shaders de GPU conservaban las constantes del estado anterior sin actualizar la apariencia visual.
- **Solución Implementada**:
  - Se declaró e implementó la función global `BumpNativeLiveMaterialRevision()` en [runtime/src/model_catalog.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/model_catalog.cpp) y [runtime/native/adapters/model_catalog_bridge.h](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/native/adapters/model_catalog_bridge.h).
  - En [runtime/src/model_material.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/model_material.cpp), cada vez que se modifican los materiales en vivo del monstruo, se invoca `BumpNativeLiveMaterialRevision()`, forzando al pipeline gráfico de Aurora a refrescar los uniformes y colores en los shaders de la GPU inmediatamente.

---

## 6. Rebranding a Project-Moga y Lanzamiento Versión 1.0

### 6.1. Rebranding Oficial del Proyecto
- **Nuevo Nombre Oficial**: **Project-Moga** (Project Moga).
- **Nueva Numeración de Versión**: **v1.0** oficial (`versionCode 1`, `versionName '1.0'`).
- **Artefactos Entregados**:
  - `Project-Moga-Android-v1.0-arm64.apk` (firmado con `oceantri.keystore`, esquema de firma v1, v2 y v3).
  - `Project-Moga-Linux-v1.0-x86_64.AppImage` (portable x86_64 con despacho nativo completo).
  - Ambos archivos disponibles tanto en `release/` como en `/var/mnt/juegos_sdb2/OceanTriRecomp Alpha 1.3/`.

### 6.2. Nueva Opción Nativa de "Idioma" en el Menú de Opciones
- **Diagnóstico y Corrección de Integración**:
  - En la compilación preliminar, la detección de pantalla verificaba erróneamente `state == 11` (que corresponde a *"Elegir un archivo"* / selección de ranura de guardado 1 a 6), haciendo que el botón apareciera flotando en la pantalla de selección de partida y no apareciera en las opciones del juego.
  - El análisis exhaustivo de la máquina de estados de la tarea de título (`0x809D3568` / `TitleTask` / `func_8097EBE4.cpp`) reveló que el menú *"Opciones de juego"* corre estrictamente en **`state == 24`** con **`substate == 0`** (lista principal de opciones).
  - Se corrigió `IsTitleOptionsMenuActive()` en [runtime/src/touch_controls.cpp](file:///mnt/juegos_sdb2/ocean%20tri%20code/runtime/src/touch_controls.cpp) para activarse exclusivamente cuando `state == 24 && (substate == 0 || m_langSubmenuOpen)`.
  - Cuando el usuario entra en un submenú nativo (como *Ajustes pantalla* o *Ajustes de sonido*, donde `substate == 1`), la opción se oculta automáticamente y reaparece limpia al regresar a la lista principal.

- **Geometría y Visuales 100% Auténticos (Escala Nativa 1024×576)**:
  - Las 5 opciones originales de MH3 poseen dimensiones exactas de 371 px de ancho por 48 px de alto, con un paso (*pitch*) vertical de 51 px (48 px de placa + 3 px de separación):
    - Opción 0 (Ajustes pantalla): `y = 131..179`
    - Opción 1 (Ajustes de sonido): `y = 182..230`
    - Opción 2 (Ajustes de efectos): `y = 233..281`
    - Opción 3 (Ajustes controles): `y = 284..332`
    - Opción 4 (Ajustes del juego): `y = 335..383`
    - **Opción 5 (Ajustes de idioma)**: posicionada exactamente a 51 px debajo de la Opción 4, en `x = 79, y = 386, w = 371, h = 48`.
  - Renderizado idéntico a las placas originales de Monster Hunter mediante OpenGL ES (`DrawMhPlaque`):
    - Placa de madera tallada oscura con marco biselado de bronce.
    - Muesca metálica lateral en el borde izquierdo.
    - Resplandor exterior dorado/ámbar (`{0.98, 0.78, 0.22}`) y madera cálida al recibir el foco del cursor o cursor táctil/ratón.
    - Cuando la opción 5 está resaltada, se cubre limpiamente la caja del pergamino inferior (`x = 110, y = 466, w = 750, h = 34`) y se dibuja el texto explicativo descriptivo: *"Cambia el idioma de los textos y diálogos del juego."* sin ningún solapamiento.

- **Navegación Unificada por Mando, Teclado y Táctil**:
  - En `state == 24`, el cursor activo del juego se almacena en `titleWork + 4430`.
  - Al estar en la Opción 4 (*Ajustes del juego*) y presionar **D-Pad Abajo** (o tecla Flecha Abajo), el foco se transfiere a la Opción 5 (*Ajustes de idioma*).
  - Al presionar **D-Pad Arriba** (o Flecha Arriba), el foco regresa inmediatamente a la Opción 4 del juego.
  - Al presionar **A** (o Enter / Espacio / toque en pantalla), se abre la ventana modal de selección de idioma.
  - Al pulsar B o Volver, se cierra la modal sin interferir con el juego.

### 6.3. Submenú y Cambio de Idioma Instantáneo en Caliente (*Hot-Swap*)
- **Submenú Modal al Estilo Clásico de Monster Hunter**:
  - Inspirado directamente en el diálogo modal de acciones de personaje (estilo de placas sobre pergamino oscuro):
    1. **Español**
    2. **English**
    3. **Français**
    4. **Deutsch**
    5. **Italiano**
    6. **Volver** (Back / Retour / Zurück / Indietro)
  - Muestra una marca de verificación dorada (`✓`) en el idioma activo actualmente.
- **Cambio Inmediato sin Reiniciar el Juego**:
  - No requiere reiniciar la aplicación:
    1. Carga los datos de texto originales de la imagen de disco (`00/data00_<lang>.bin`) mediante `GameDiscImage().ReadFile()`.
    2. Sobrescribe la memoria MEM2 (`0x90F49000`) y reconstruye el arreglo de tablas de texto en `0x80796FAC` (`_sbss`).
    3. Actualiza los registros de lenguaje del sistema Wii SC (`0x8065AA61`) y del juego (`0x8065AA69`).
    4. Persiste la selección en `MH3UI.language` y en la variable de entorno `MH3_LANGUAGE`.
    5. Todos los diálogos, menús y textos se actualizan en vivo al instante.
- **Sin Modificación de ROM (100% Nativo del Ejecutable)**:
  - Todo se realiza en tiempo de ejecución en la memoria del motor C++ (Project-Moga). La ROM del juego original permanece intacta.
- **Control Universal**:
  - Totalmente navegable mediante pantalla táctil en dispositivos móviles, ratón en PC/Linux y mando físico (D-Pad vertical y botones A/B).


---

## 7. Cambios Implementados desde la Versión 1.7 a la Versión 1.8

### 7.1. Skins 3D Personalizadas (`.glb`) y Conversor SFM → GLB (`scripts/sfm_to_glb*.py`)
- **Soporte nativo de Skins 3D glTF 2.0 (`.glb`)** (`runtime/src/custom_skins.cpp`, `runtime/include/custom_skins.h`):
  - Carga directa de modelos `.glb` desde `mods/skins/` con mapeo automático al esqueleto del cazador de MH3 (`WST-00`, `BD-00/01`, `NK-00`, `HD-00`, `AL/AR-00..03`, `LL/LR-00..03`) y *GPU skinning* hasta 128 huesos.
  - Selección en vivo integrada dentro del Baúl de Objetos (`Armadura Superp.` → pestaña **Skins**).
- **Herramienta Conversora SFM → GLB con GUI 3D y CLI** (`scripts/sfm_to_glb.py`, `scripts/sfm_to_glb_gui.py`):
  - Conversor *clean-room* en Python puro para transformar modelos Source Filmmaker (`.mdl`, `.vvd`, `.dx90.vtx`, `.vmt`, `.vtf` y paquetes `.zip`/`.rar`/`.7z`) en `.glb` compatibles con Project Moga.
  - Visor OpenGL 3D interactivo para elegir *skin groups*, *bodyparts*, fusionar múltiples `.mdl`, omitir materiales y ajustar resolución de texturas y altura del personaje.
  - Documentación completa publicada en [`docs/SFM_TO_GLB_GUIDE.md`](docs/SFM_TO_GLB_GUIDE.md).

### 7.2. Menú Nativo `Opcs.` en el Menú Select (`-`) y Sistemas en 2 Páginas
- **Integración 100% nativa** (`runtime/src/start_port_menu.cpp`, `runtime/include/start_port_menu.h`):
  - Pestaña `Opcs.` acoplada al menú Select (`-`) con los sprites y la fuente bitmap originales de Capcom en 5 idiomas (ES, EN, FR, DE, IT) y navegación completa con mando, teclado y controles táctiles virtuales.
  - Submenús nativos: **Gráficos**, **Sistemas** (`1/2` y `2/2`), **Controles** (`Diseño`, `Visibilidad`, `Opacidad`, `Sensibilidad táctil`, `Botones especiales` M1–M4, `Distribución mando` y `Distribución teclado`), **Logros** y **Guardado** (`Exportar`, `Importar`, `Crear respaldo`).
- **Navegación auténtica por páginas en `Sistemas`**:
  - Izquierda / Derecha (o `L`/`R`) cambian de página (`1/2` ↔ `2/2`) sin alterar valores por error; al pulsar **`A`** sobre una opción se activa el modo de edición resaltado en dorado (`< Valor >`) para ajustar con Izquierda/Derecha y confirmar con `A`/`B`.

### 7.3. HUD Moderno estilo Monster Hunter Wilds (`HUD dinámico`)
- **Renderizado vectorial HiDPI** (`runtime/src/wilds_hud.cpp`, `runtime/src/hud_draw.cpp`, `runtime/src/touch_controls.cpp`):
  - Barra de vida con **electrocardiograma (ECG) animado** en tiempo real según estado de combate, peligro o veneno, barra roja recuperable y estela de daño.
  - Barra de stamina con indicador de hambre, destello de Zumo de Poder, y hoja curva de filo con destello metálico al afilar.
  - **Barra de oxígeno vertical en su posición original a la izquierda** (anclaje nativo `2988 + 2993`), drenando de arriba hacia abajo con altura proporcional al oxígeno máximo, burbujas animadas bajo el agua y alerta roja con poco aire.
  - **Alineación exacta en `4:3`, `16:9` y `Nativa` (ultrawide):** usa el borde izquierdo real de las barras nativas (`2974 + 2975`, `2969`) y las dimensiones reales de proyección (`ScreenWidth`/`ScreenHeight`), corrigiendo el desfase en `4:3` y el solapamiento con el reloj en `Nativa`.

### 7.4. Editor Completo del HUD en Partida (`Editar HUD`)
- **Nuevo módulo `HudLayout`** (`runtime/include/hud_layout.h`, `runtime/src/hud_layout.cpp`, integrado en `native_ui.cpp::ScreenOrtho`, `hud_draw.cpp` y `touch_controls.cpp`):
  - Accesible desde **`Opcs. -> Sistemas -> Página 2/2 -> Editar HUD`**.
  - Permite mover y redimensionar (`40%` a `180%`) **los 8 bloques independientes del HUD en vivo** sobre la partida y guardar la disposición en `hud_layout.cfg`:
    1. **Reloj**
    2. **Vida y Stamina**
    3. **Oxígeno**
    4. **Arma / Filo**
    5. **Equipo (Cha-Cha / Jugadores)**
    6. **Mapa** *(completamente independiente de Objetos)*
    7. **Objetos / Bolsa**
    8. **Avisos / Otros**
  - Compatible con toque/arrastre, ratón, mando y teclado, con barra flotante inteligente que se reposiciona automáticamente para no tapar el elemento seleccionado.

### 7.5. Mecánicas Modernas Opcionales (`Beber al andar`, `Ballesta móvil`, `Vibración estilo Rise`)
- **Beber al andar (`DrinkWalk`):** permite caminar o nadar lentamente al beber pociones y bebidas (`runtime/src/drink_walk.cpp`).
- **Ballesta móvil (`BowgunModern`, estilo MH Rise):** apuntado sobre el hombro manteniendo `R`, disparo y recarga en movimiento usando las animaciones reales de caminata de ballesta (`1004`/`1053`), degradado suave por hueso a lo largo de la columna (`LL/LR` → `WST` → `COG` → `BD-00` → `BD-01`) y giro suave al caminar recargando sin girar sobre el propio eje (`runtime/src/bowgun_modern.cpp`).
- **Vibración estilo MH Rise (`RiseRumble`):** 3 niveles de intensidad (Suave, Normal, Fuerte) con patrones hápticos dedicados (`runtime/src/rise_rumble.cpp`).

### 7.6. Compatibilidad Ampliada de Mandos y Vibración PS4 DualShock 4
- **Hints de SDL3 antes de inicializar entrada** (`aurora-main/lib/window.cpp`, `aurora-main/lib/input.cpp`): activados `SDL_HINT_JOYSTICK_ENHANCED_REPORTS`, HIDAPI (PS4, PS5, Switch, Joy-Con, Xbox), DirectInput, RawInput y XInput para desbloquear la vibración Bluetooth/USB en **PS4 DualShock 4** y **PS5 DualSense**.
- **Respaldo completo por `SDL_Joystick` crudo** (`runtime/src/controller_host.cpp`):
  - Detecta y utiliza mandos genéricos USB/Bluetooth sin perfil en SDL (filtrando acelerómetros y sensores del sistema en Android).
  - Soporta sticks analógicos (detección automática de ejes de gatillos), cruceta HAT, remapeo personalizado de botones genéricos, vibración `SDL_RumbleJoystick` con pulsos estables de `250 ms` y carga opcional de `gamecontrollerdb.txt` desde la carpeta `MH3`.

### 7.7. Rebrand Completo a `Project-Moga`
- Unificación de rutas y nombres a **Project-Moga** en Android (`com.projectmoga.mh3`, `ProjectMogaActivity`, logs `project-moga_*.txt`), Linux (`~/.local/share/Project-Moga`, `Project-Moga.log`, `project-moga.desktop`) y Windows (`ProjectMoga.exe`), manteniendo la carpeta de partidas y datos de Android en `/storage/emulated/0/MH3`.

---

## 8. Cambios Implementados desde la Versión 1.8 a la Versión 1.8.5

### 8.1. Correcciones del Editor de HUD (`runtime/include/hud_layout.h`, `runtime/src/hud_layout.cpp`, `runtime/src/hud_draw.cpp`, `runtime/src/touch_controls.cpp`)
- **Texto de objetos anclado a su caja:** se agregó vaciado del buffer de fuentes nativo (`0x8005CA08`) antes y después de cada bloque `HudLayout::ScopedElement`, logrando que los nombres de objetos (`"Poción"`, munición, etc.) se muevan y escalen junto a la caja de **Objetos**.
- **Cofres y menús intactos:** se retiró toda transformación de `HudLayout` sobre las ramas de Caja de suministros / entregas / cofres de campo (`0x802E5EF4`, `0x802E64D0`, `0x802E6B10`), evitando que se desplacen o escalen al mover el Mapa.
- **Limitado estrictamente a los 7 elementos del HUD en partida:** **Reloj**, **Vida y Stamina**, **Oxígeno**, **Arma / Filo** (incluyendo ahora la hoja de filo del HUD moderno), **Equipo** (tu nombre, Cha-Cha y jugadores online), **Mapa** y **Objetos**, con cajas iniciales alineadas a sus posiciones reales en pantalla.

### 8.2. Menú Nativo `Opcs.` Disponible en Online / Loc Lac (`runtime/include/start_port_menu.h`, `runtime/src/start_port_menu.cpp`, `runtime/src/touch_controls.cpp`)
- **Carrusel nativo de 3 pestañas visibles:** en Loc Lac (`Cazador | Info | Online`), pulsar **Derecha** desde `Online` o **Izquierda** desde `Cazador` entra en `Opcs.` mostrando el carrusel `< Info | Online | Opcs.` en los 5 idiomas, preservando el tamaño original del marco (`256px`) en `4:3`, `16:9` y `Nativa`.
- **Atajo nativo `[L] Opcs.`:** botón nativo (`obj[220]` + fuente bitmap de MH3) ubicado bajo la esquina izquierda de la caja de descripción frente a `[R] Notas de cazador`, utilizable con botón **`L`** (tecla `Q`) o toque/clic directo.

### 8.3. Botón Rápido para Mostrar/Ocultar Controles Táctiles en Android (`runtime/src/touch_controls.cpp`)
- **Solo Android (`#ifdef __ANDROID__`):** botón discreto en la esquina superior derecha con ícono vectorial de mando (translúcido cuando los botones están visibles; borde cian con línea roja cuando están ocultos) para reactivar u ocultar los controles táctiles al instante sin quedar atrapado si no se usa mando físico.

### 8.4. Pantalla Completa Real en Android < 15 — PR #38 por `@abarchin` (`packaging/android/src/org/libsdl/app/SDLActivity.java`)
- Integrado `applyImmersiveMode(Window)` que aplica `layoutInDisplayCutoutMode` (`ALWAYS` en API 30+, `SHORT_EDGES` en API 29) escribiéndolo correctamente con `window.setAttributes(lp)` y oculta status/navigation bars mediante `WindowInsetsController` + flags legacy en `onCreate`, `onWindowFocusChanged`, cambios de estilo de ventana y `rehideSystemUi`, eliminando la barra negra superior en dispositivos Android 10–14 como la AYN Thor.

### 8.5. Cámara Libre sin Autocentrado (`runtime/src/camera_input.cpp`, `runtime/src/field_camera.cpp`)
- Desactivado el giro automático horizontal detrás del cazador al caminar/correr/nadar (`swingBack` / `follow`) y el retorno vertical automático a 0° tras 1 segundo (`kPitchHold`) / auto-inclinado bajo el agua.
- El centrado manual con **`L`**, la **Cámara Objetivo** y el apuntado con ballesta/balista/cañón se mantienen intactos.

### 8.6. Corrección de Vibración Prolongada en Katana y Mandos (`runtime/src/rise_rumble.cpp`, `runtime/src/controller_host.cpp`, `runtime/src/touch_controls.cpp`)
- **Aura espiritual de Katana corregida:** `plw + 0x386` usa escala `0..100` (niveles `0`, `1..40` Blanca, `41..80` Amarilla, `81..100` Roja según `func_8027492C`); ahora dispara un único pulso limpio de `180 ms` al subir de nivel con cooldown de `120 ms` entre cortes espirituales.
- **Curva de decaimiento limpia:** `ApplyMotorCurve` desciende suavemente hasta `0` sin mantener el piso del 50% en colas residuales, y `StepCameraShake` corta limpiamente por debajo de `0.04`.
- **Control de ritmo FF en mandos USB/Bluetooth:** `UpdateGamepadRumble` respeta un intervalo mínimo de `>= 20 ms` en actualizaciones activas con pulsos de `150 ms` y confirmación de parada, evitando saturar la cola de vibración en combos rápidos.
- **Limpieza de logs:** eliminado el log de depuración `UpdateSample buttons active` que llenaba `Project-Moga.log` en cada frame al mantener pulsado un botón.
