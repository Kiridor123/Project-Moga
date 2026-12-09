# Project Moga 🦖🌊💻🐧📱

[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue.svg)](LICENSE)
[![Platforms: Windows | Linux | Android](https://img.shields.io/badge/Platforms-Windows%20x64%20%7C%20Linux%20x86__64%20%7C%20Android%20ARM64-green.svg)](https://github.com/Kiridor123/Project-Moga)
[![Latest Release](https://img.shields.io/badge/Release-v1.8.5-brightgreen.svg)](https://github.com/Kiridor123/Project-Moga/releases)
[![Crossplay: PC / Android / Consolas](https://img.shields.io/badge/Online-Crossplay%20MH3SP-orange.svg)](https://github.com/Kiridor123/Project-Moga/releases)

**Project Moga** (anteriormente *OceanTriRecomp Android & Linux*) es una bifurcación multiplataforma de **[krisztsa/OceanTriRecomp](https://github.com/krisztsa/OceanTriRecomp)** que lleva **Monster Hunter Tri** de forma nativa a **Windows (x64)**, **Linux (x86_64 AppImage)** y **Android (ARM64)** mediante recompilación estática de código (AOT — *Ahead-of-Time*), logrando rendimiento nativo hasta 120 FPS y **multijugador online con crossplay total** sin necesidad de emulación pesada.

---

## ✨ Novedades Destacadas (v1.8.5)

- **🌐 Menú Nativo `Opcs.` ahora disponible en Online (Loc Lac):**
  - Carrusel nativo de pestañas (`< Info | Online | Opcs.`) sin alterar el ancho del menú original (`4:3`, `16:9` y `Nativa`), más un botón nativo **`[L] Opcs.`** alineado junto a `[R] Notas de cazador` accesible por mando (`L`), teclado (`Q`) o toque/clic.
- **📱 Botón Rápido para Ocultar/Mostrar Controles Táctiles (Solo Android):**
  - Botón discreto en la esquina superior derecha de Android para alternar los controles táctiles en cualquier momento, evitando quedarse sin botones si no se tiene mando físico.
- **📱 Corrección de Pantalla Completa / Barra Negra Superior en Android < 15 (PR #38 por `@abarchin`):**
  - Modo inmersivo real con `setAttributes()` para el recorte de pantalla (*display cutout*) y `WindowInsetsController` en dispositivos Android 10–14 como la AYN Thor.
- **🎥 Cámara Libre sin Autocentrado:**
  - Desactivado el autocentrado horizontal al caminar/nadar y el autonivelado vertical que devolvía la cámara a 0° tras 1 segundo; el centrado manual con `L` y la Cámara Objetivo siguen funcionando con normalidad.
- **📐 Editor de HUD Pulido (7 elementos exactos):**
  - El texto de los objetos (`"Poción"`, munición, etc.) ahora se mueve anclado a su caja, los cofres/Caja de suministros ya no se mueven con el Mapa y la hoja de filo del HUD moderno sigue a **Arma / Filo**.
- **⚔️ Vibración de Katana y Mandos Corregida:**
  - Corregida la vibración prolongada tras el último combo espiritual de la Katana (lectura exacta de los niveles de aura `0..100`, curva de decaimiento suave hasta 0 y ritmo de envío estable para mandos USB/Bluetooth).
- **🎨 Skins 3D Personalizadas (`.glb`) + Conversor SFM → GLB con Visor 3D:**
  - Soporte nativo para cargar modelos 3D personalizados en formato **glTF 2.0 (`.glb`)** con *GPU skinning* hasta 128 huesos, equipables en vivo desde el Baúl de Objetos (**`Armadura Superp.`** → pestaña **Skins**).
  - Nueva herramienta en Python con **interfaz gráfica 3D OpenGL** y línea de comandos (`scripts/sfm_to_glb.py` y `scripts/sfm_to_glb_gui.py`) para convertir modelos de Source Filmmaker (`.mdl`, `.vvd`, `.dx90.vtx`, `.vmt`, `.vtf`, incluso dentro de `.zip`, `.rar` o `.7z`) a `.glb` listos para el juego.
  - 📖 **Guía completa paso a paso:** consulta [`docs/SFM_TO_GLB_GUIDE.md`](docs/SFM_TO_GLB_GUIDE.md).
- **🧭 Menú Nativo `Opcs.` integrado en el Menú Select (`-`):**
  - Construido 100 % con las texturas y fuente bitmap originales de Monster Hunter Tri en **5 idiomas** (Español, English, Français, Deutsch, Italiano) con **cambio de idioma instantáneo sin reiniciar**.
  - Categorías dedicadas de **Gráficos**, **Sistemas** (2 páginas `1/2` y `2/2` con navegación estilo MH3), **Controles** (Diseño `.PNG`, Macros M1–M4, Mando y Teclado), **Logros** y **Guardado** (exportar, importar y respaldar partidas).
- **💓 HUD Moderno estilo Monster Hunter Wilds (`HUD dinámico`) + Editor del HUD:**
  - Barra de vida con **electrocardiograma (ECG) reactivo**, barra de stamina, hoja de filo y **barra de oxígeno vertical en su posición original a la izquierda**, con alineación exacta en **`4:3`**, **`16:9`** y **`Nativa`**.
  - Editor en vivo (**`Opcs. -> Sistemas -> Página 2/2 -> Editar HUD`**) para mover y escalar (`40 %`–`180 %`) los **7 elementos del HUD**: **Reloj**, **Vida y Stamina**, **Oxígeno**, **Arma / Filo**, **Equipo**, **Mapa** y **Objetos**.
- **🏹 Mecánicas Modernas Opcionales en `Sistemas`:**
  - **Beber al andar (`Drink & Walk`):** camina o nada lentamente mientras consumes pociones y bebidas.
  - **Ballesta móvil (`Mobile Bowgun`, estilo MH Rise):** apuntado sobre el hombro manteniendo `R` con retícula centrada, movimiento al disparar y recargar con animación de caminata de ballesta (`1004`/`1053`), transición suave en la columna y giro natural sin girar sobre el propio eje.
  - **Vibración estilo MH Rise:** 3 niveles de intensidad (Suave, Normal, Fuerte) con retroalimentación háptica por golpes, rugidos, bloqueos y disparos.
- **🎮 Compatibilidad Ampliada de Mandos y Vibración PS4 DualShock 4:**
  - Habilitada la vibración por Bluetooth y USB en **PS4 DualShock 4** y **PS5 DualSense** (`SDL_HINT_JOYSTICK_ENHANCED_REPORTS`), además de Nintendo Switch Pro y Xbox.
  - Nuevo soporte completo de respaldo **`SDL_Joystick` crudo** para mandos genéricos USB/Bluetooth que no figuran en la base de SDL (filtrado de sensores en Android, remapeo de botones genéricos, vibración `SDL_RumbleJoystick` y carga opcional de `gamecontrollerdb.txt` desde la carpeta `MH3`).
- **🏷️ Rebrand Completo a `Project-Moga`:**
  - Identidad unificada en Android (`com.projectmoga.mh3`, logs `project-moga_*.txt`), Linux (`~/.local/share/Project-Moga`) y Windows, manteniendo las partidas y datos de Android en `/storage/emulated/0/MH3`.

### Mejoras heredadas de versiones anteriores (v1.7 / v1.6.5)
- **Port Nativo para Windows x64 con Crossplay Completo** (Vulkan + respaldo ANGLE Direct3D 11 + Winsock2 para jugar en Loc Lac con Android, Linux y consolas Wii/Wii U/Dolphin).
- **Armadura Superpuesta nativa (*Transmog / Layered Armor*)** desde el Baúl de Objetos.
- **Cámara de Objetivo (*Target Camera* estilo MH3U / MH4U)** con medallas táctiles/mando e icono de captura pulsante.
- **Sistema de Logros Nativo (198 Logros — 3.814 pts)**, **números de daño flotantes**, **físicas a 90 / 120 FPS** y **Linux AppImage en Debian 11 (`glibc 2.31+`)**.

---

## 📚 Documentación y Herramientas

- **[Guía del Conversor de Skins SFM → GLB (`docs/SFM_TO_GLB_GUIDE.md`)](docs/SFM_TO_GLB_GUIDE.md):** cómo transformar modelos SFM (`.mdl`/`.vvd`/`.vtx`/`.vmt`/`.vtf`) a `.glb` con el visor 3D (`scripts/sfm_to_glb_gui.py`) o CLI (`scripts/sfm_to_glb.py`) e instalarlos en `mods/skins/`.
- **[Registro Técnico de Cambios (`cambios.md`)](cambios.md):** historial detallado de mejoras, arquitectura y correcciones versión por versión.
- **[Multijugador Online (`docs/online.md`)](docs/online.md):** detalles de conexión con `mh3sp.com` y crossplay.

---

## 🙏 Reconocimientos y Proyectos Base

Este proyecto es una bifurcación y extensión directa del trabajo de otros desarrolladores. Con total transparencia, estos son los proyectos y autores que hacen posible **Project Moga**:

### Proyecto Base: OceanTriRecomp

> **Bifurcación directa (fork) de [krisztsa/OceanTriRecomp](https://github.com/krisztsa/OceanTriRecomp)**
>
> Todo el mérito por la arquitectura de recompilación estática PowerPC → C++, el renderizador moderno con Aurora HAL y el runtime nativo pertenece a **[krisztsa](https://github.com/krisztsa)**. **Project Moga** mantiene su base como bifurcación de OceanTriRecomp y la extiende con soporte para **Windows x64 con crossplay**, **Android ARM64**, **Linux AppImage**, controles táctiles, Transmog, Cámara de Objetivo y mejoras de calidad de vida.

### Servidor Online: MH3SP (Monster Hunter 3 Server Project)

> El modo online (Ciudad de Loc Lac) utiliza una implementación derivada de **[sepalani/MH3SP](https://github.com/sepalani/MH3SP)**, creado por **[Sepalani](https://github.com/sepalani)**.
>
> - **Repositorio del servidor**: [sepalani/MH3SP](https://github.com/sepalani/MH3SP) — Licencia AGPL-3.0
> - **Parches de cliente**: [sepalani/MH3SP-patcher](https://github.com/sepalani/MH3SP-patcher)
>
> El archivo [`mh3sp_native_server.cpp`](runtime/src/mh3sp_native_server.cpp) es una adaptación nativa en C++ del servidor Python original de MH3SP, distribuida bajo la misma licencia AGPL-3.0. La conexión online por defecto apunta al servidor comunitario `mh3sp.com`, permitiendo **crossplay** entre **Windows, Linux, Android y consolas (Wii / Wii U / Dolphin)**.

### Sistema de Logros: RetroAchievements.org

> El catálogo de **198 logros** (57 de la Aldea de Moga y 141 de la Ciudad de Loc Lac) está basado e inspirado con profundo agradecimiento en el trabajo de **[RetroAchievements.org](https://retroachievements.org/)** y del desarrollador comunitario **Gudra**:
>
> - **Set Base — Aldea de Moga (57 logros)**: [Monster Hunter Tri (Game #208)](https://retroachievements.org/game/208)
> - **Subset — Ciudad Loc Lac (141 logros)**: [Monster Hunter Tri — Loc Lac (Set #36536)](https://retroachievements.org/game/208?set=36536)
>
> Todo el mérito por el diseño, curación, títulos, descripciones y puntuación de estos desafíos pertenece a **RetroAchievements.org** y a su creador (**Gudra**). La integración en Project Moga es un rastreador **100 % local y offline** para conveniencia de los jugadores; no está afiliado oficialmente con RetroAchievements ni sincroniza puntuaciones con sus servidores.

### Toolchain de Recompilación: WiiCompiled

> El traductor estático PowerPC → C++ y el ABI bridge provienen de **WiiCompiled** (commit `85f250155f`).
> Consultar [`toolchain/ORIGIN.md`](toolchain/ORIGIN.md) y [`toolchain/THIRD-PARTY-NOTICES.md`](toolchain/THIRD-PARTY-NOTICES.md) para detalles y licencias (GPLv3).

### 👥 Colaboradores y Contribuciones de la Comunidad

- **[Álvaro Barchín (@abarchin)](https://github.com/abarchin)**:
  - **Audio:** Recuperación y reconexión automática del stream de audio en Android tras suspender la app o cambiar a otra aplicación (`AAudio` lifecycle fix).
  - **Gráficos / Efectos:** Corrección del orden de iluminación en efectos de partículas (`CalcCollected`), solucionando el destello blanco/textura sin iluminar al golpear monstruos o levantar polvo al correr.
  - **Controles:** Opción para auto-ocultar la rueda de ajustes (`⚙`) tras inactividad táctil (3 s, 5 s, 10 s).

### Otros Proyectos Utilizados

| Proyecto | Uso | Licencia |
|----------|-----|----------|
| [Aurora (encounter/aurora)](https://github.com/encounter/aurora) | HAL gráfico SDL3 + Vulkan / ANGLE D3D11 / OpenGL ES 3.0 | MIT |
| [libSDL3](https://github.com/libsdl-org/SDL) | Ventana, audio, input multiplataforma | zlib |
| [Dolphin Emulator](https://github.com/dolphin-emu/dolphin) | Referencia de comportamiento hardware, Riivolution y paquetes de texturas HD | GPL-2.0 |
| [Crypto++](https://github.com/weidai11/cryptopp) | Criptografía de red (SHA-1, ECDSA) | BSL-1.0 |
| [pugixml](https://github.com/zeux/pugixml) | Parser XML para parches Riivolution | MIT |
| [toml11](https://github.com/ToruNiina/toml11) | Configuración de ajustes | MIT |
| [stb_dxt](https://github.com/nothings/stb) | Compresión de texturas DXT | MIT/Public Domain |

---

## 📲 Instalación

### 🪟 Windows (x64 Portable — Crossplay completo)
1. Dirígete a la sección de **[Releases](https://github.com/Kiridor123/Project-Moga/releases)** y descarga `Project-Moga-Windows-v1.8.5-x64.zip`.
2. Descomprime el archivo ZIP en la carpeta de tu preferencia.
3. Ejecuta `ProjectMoga.exe` y selecciona tu copia legal de *Monster Hunter Tri* (`.rvz` o `.iso` PAL `RMHP08`).
4. Abre el menú de opciones del port desde **Select (`-`) → `Opcs.`** en partida (incluye en Online con `[L] Opcs.` o carrusel de pestañas).

### 🐧 Linux (x86_64 AppImage — compatible con `glibc 2.31+`)
1. Descarga `Project-Moga-Linux-v1.8.5-x86_64.AppImage` desde **[Releases](https://github.com/Kiridor123/Project-Moga/releases)**.
2. Dale permisos de ejecución (`chmod +x Project-Moga-Linux-v1.8.5-x86_64.AppImage`) y ejecútalo.
3. Selecciona tu copia legal de *Monster Hunter Tri* (`.rvz` / `.iso` PAL `RMHP08`) cuando se solicite.

### 📱 Android (ARM64)
1. Dirígete a la sección de **[Releases](https://github.com/Kiridor123/Project-Moga/releases)** y descarga `Project-Moga-Android-v1.8.5-arm64.apk`.
2. Instálalo en tu dispositivo Android (permite fuentes desconocidas si tu navegador lo solicita).
3. Abre **Project Moga**. En la pantalla de bienvenida, selecciona tu copia legal de *Monster Hunter Tri* (`.iso` o `.rvz`, versión europea `RMHP08`).
4. ¡A cazar!

---

## 🛠️ Requisitos

- **Windows**: Windows 10 / 11 de 64 bits con GPU compatible con Vulkan o Direct3D 11.
- **Linux**: Distribución x86_64 con `glibc 2.31+` (Debian 11+, Ubuntu 20.04+, Fedora, Arch, SteamOS) y OpenGL / Vulkan.
- **Android**: Procesador ARM64 (ARMv8-A), Android 10 (API 29) o superior, OpenGL ES 3.0+.
- **Almacenamiento**: Alrededor de 3 a 5 GB libres para los datos del juego y texturas HD opcionales.

---

## 🏗️ Compilar desde el Código Fuente (Build from Source)

### Windows x64 (cross-compilación desde Linux con `llvm-mingw`)
```bash
./scripts/build-windows.sh
```
Genera `release/Project-Moga-Windows-v1.8.5-x64.zip`.

### Linux x86_64 AppImage (contenedor Debian 11 / `glibc 2.31`)
```bash
./scripts/build-linux-appimage.sh
```
Genera `release/Project-Moga-Linux-v1.8.5-x86_64.AppImage`.

### Android ARM64 APK
```bash
# Prerrequisitos: Android NDK r28+, SDK Build-Tools 35, CMake 3.28+, Ninja, JDK 17+
./gradlew assembleRelease
```
O mediante el script de empaquetado manual en `packaging/android/build_apk.sh`.

---

## ⚖️ Licencia y Descargo de Responsabilidad (Disclaimer)

### Licencia del Código
Este proyecto está distribuido bajo la licencia **GNU General Public License v3.0 (GPLv3)**. Consulta el archivo [LICENSE](LICENSE) para más detalles.

### Descargo de Responsabilidad Legal
- **Monster Hunter** y **Monster Hunter Tri** son marcas registradas de **Capcom Co., Ltd.**
- **Wii** es una marca registrada de **Nintendo Co., Ltd.**
- Este proyecto es un esfuerzo independiente de código abierto con fines de investigación, compatibilidad y preservación histórica. No está afiliado, respaldado, asociado ni patrocinado por Capcom ni por Nintendo.
- **Este repositorio y sus versiones compiladas (Releases) NO contienen ni distribuyen ningún archivo con derechos de autor, código propietario, modelos, texturas, música ni archivos ROM del juego original.** El usuario final debe suministrar su propia copia legalmente adquirida de *Monster Hunter Tri* para generar o cargar los datos necesarios en la aplicación.
