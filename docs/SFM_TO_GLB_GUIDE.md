# Guía del Conversor SFM → GLB (`sfm_to_glb`)

Herramienta en Python para convertir modelos de **Source Filmmaker (SFM)** (`.mdl`, `.vvd`, `.dx90.vtx`, `.vmt`, `.vtf`) a **glTF 2.0 binario (`.glb`)** compatibles con el sistema de *custom skins* de **Project Moga (Monster Hunter Tri Recomp)**.

> [!IMPORTANT]
> **Aviso legal y de contenido:** Esta herramienta es un conversor de formato genérico escrito desde cero (*clean-room*). No incluye ni distribuye modelos, texturas ni personajes de terceros. El usuario es responsable de utilizar únicamente modelos propios o con una licencia que permita su uso y conversión (por ejemplo, Creative Commons `CC0` / `CC-BY` o modelos originales con permiso del autor).

---

## 1. Requisitos

- **Python 3.10+**
- **Pillow** (procesamiento y decodificación de texturas VTF → PNG)
- **PySide6** *(solo necesario para la interfaz gráfica 3D)*
- **Opcional:** `7z` (`p7zip-full` / 7-Zip) o `unrar` si deseas abrir directamente archivos `.rar` o `.7z` desde la GUI (los `.zip` y carpetas descomprimidas funcionan sin programas externos).

Instalación rápida de dependencias:

```bash
pip install pillow PySide6
```

---

## 2. Uso con Interfaz Gráfica 3D (Recomendado)

Ejecuta cualquiera de los dos comandos:

```bash
python3 scripts/sfm_to_glb.py
# o directamente:
python3 scripts/sfm_to_glb_gui.py
```

### Flujo paso a paso
1. **Abrir paquete o carpeta:** Selecciona un archivo `.zip`, `.rar`, `.7z` o una carpeta que contenga los directorios `models/` y `materials/`.
2. **Seleccionar uno o varios `.mdl`:** Puedes elegir un solo modelo o marcar varios `.mdl` que compartan esqueleto (por ejemplo, cuerpo base + atuendo/cabello) para fusionarlos automáticamente en un único `.glb`.
3. **Previsualizar en 3D:**
   - Arrastra con el botón izquierdo para rotar 360°, rueda del ratón para zoom, botón derecho/medio para desplazar (*pan*).
   - Cambia **Skin Group** (variantes de textura/color), **Bodyparts** (accesorios, cabello, ropa, piezas opcionales) y marca los **materiales a omitir** viendo el resultado al instante en el visor OpenGL.
4. **Ajustar calidad y exportar:**
   - Elige el tamaño máximo de textura (`2048`, `1024` o `512` px) y la altura normalizada del personaje (por defecto `1.68` m).
   - Selecciona la ruta de salida (por defecto apunta a la carpeta `mods/skins/` del port) y pulsa **Exportar `.glb`**.

---

## 3. Uso por Línea de Comandos (CLI)

### Inspeccionar variantes de un `.mdl` (`--info`)
Muestra la versión del MDL, cantidad de huesos, grupos de skins (`--skin`) y bodyparts disponibles (`--bodyparts`):

```bash
python3 scripts/sfm_to_glb.py --info --mdl ruta/a/models/personaje.mdl
```

### Convertir un modelo a `.glb`

```bash
python3 scripts/sfm_to_glb.py \
  --root ruta/carpeta_mod \
  --mdl ruta/carpeta_mod/models/personaje.mdl \
  --skin 0 \
  --bodyparts "0=0,1=2" \
  --height 1.68 \
  --max-tex 1024 \
  --out mi_skin.glb
```

### Fusionar varios `.mdl` (cuerpo base + atuendo)

Repite `--mdl` (y opcionalmente `--bodyparts` en el mismo orden):

```bash
python3 scripts/sfm_to_glb.py \
  --root ruta/carpeta_mod \
  --mdl ruta/carpeta_mod/models/cuerpo.mdl --bodyparts "0=0" \
  --mdl ruta/carpeta_mod/models/traje.mdl  --bodyparts "0=1" \
  --skip-materials "eyeball_l,eyeball_r" \
  --out personaje_completo.glb
```

### Parámetros disponibles

| Parámetro | Descripción | Predeterminado |
|---|---|---|
| `--gui` | Fuerza el lanzamiento de la interfaz gráfica 3D | *(automático sin args)* |
| `--info` | Lista huesos, *skin families* y *bodyparts* del `.mdl` y sale | `false` |
| `--root DIR` | Carpeta raíz que contiene `models/` y `materials/` | *(requerido)* |
| `--mdl FILE` | Ruta a un archivo `.mdl` (repetible para fusionar rigs) | *(requerido)* |
| `--bodyparts STR` | Selección `bp=variante,...` por cada `--mdl` | `0` en todos |
| `--skin N` | Índice de *skin family* (variante de materiales) | `0` |
| `--height METROS` | Altura objetivo del personaje en metros | `1.68` |
| `--max-tex PX` | Resolución máxima de cada textura embebida | `2048` |
| `--skip-materials LIST` | Nombres de materiales separados por comas a omitir | *(ninguno)* |
| `--out FILE` | Ruta del archivo `.glb` de salida | *(requerido)* |

---

## 4. Cómo Funciona Internamente

El pipeline de `scripts/sfm_to_glb.py` ejecuta las siguientes etapas en Python puro (sin SDK propietario de Valve):

1. **Lectura del esqueleto y metadatos (`MDL v44–v49`):**
   - Parsea cabecera `studiohdr_t`, jerarquía de huesos (`mstudiobone_t`), cuaterniones/matrices de pose base, tabla de *skin families*, rutas de búsqueda de materiales (`cdmaterials`) y *bodyparts* / *submodels*.
2. **Lectura de geometría (`VVD v4` + `VTX v7`):**
   - Carga vértices (posición, normal, UV y hasta 3 pesos de huesos por vértice) aplicando la tabla de *fixups* de LOD0.
   - Parsea las tiras/grupos de triángulos de `.dx90.vtx` soportando tanto cabeceras estándar (25/27 bytes) como cabeceras extendidas de SFM v49 (33/35 bytes).
3. **Fusión multi-MDL y colapso inteligente de huesos (`<= 128` huesos):**
   - Si se combinan varios `.mdl`, unifica los huesos por nombre sobre el esqueleto maestro.
   - Si el rig supera los ~120 huesos (habitual en modelos SFM con decenas de huesos faciales, de dedos, cabello o *twist*), colapsa automáticamente los huesos auxiliares sobre su ancestro esquelético principal y re-normaliza los pesos de vértice para respetar el límite de **128 huesos** del *GPU skinning* del port.
4. **Conversión de coordenadas y escala:**
   - Transforma el espacio de Source Engine (**Z-up, -Y forward**) al estándar glTF 2.0 (**+Y up, +Z forward**), recalculando posiciones, normales, poses de nodos y matrices inversas de enlace (*Inverse Bind Matrices*).
   - Normaliza la altura total del modelo a `--height` (por defecto `1.68` m) apoyando los pies en `Y = 0`.
5. **Resolución de materiales y texturas (`VMT` + `VTF v7.1–v7.5`):**
   - Busca cada archivo `.vmt` dentro de `materials/` (insensible a mayúsculas/minúsculas), extrae `$basetexture`, flags de transparencia (`$alphatest`, `$translucent`, `$nocull`) y color base.
   - Decodifica texturas `.vtf` directamente (formatos `DXT1`, `DXT3`, `DXT5`, `RGBA8888`, `BGRA8888`, `RGB888`), redimensiona si superan `--max-tex` y las incrusta como PNG dentro del `.glb`.
6. **Empaquetado binario glTF 2.0 (`.glb`):**
   - Genera el chunk `JSON` + chunk `BIN` alineados a 4 bytes con mallas, `JOINTS_0`, `WEIGHTS_0`, `TEXCOORD_0`, materiales PBR y `inverseBindMatrices` listos para cargarse en `runtime/src/custom_skins.cpp`.

---

## 5. Instalación en Project Moga

Copia tus archivos `.glb` generados en la carpeta `mods/skins/` correspondiente a tu plataforma:

- **Linux:** `~/.local/share/Project-Moga/mods/skins/` *(o `$MH3_USER_DIR/mods/skins/`)*
- **Windows:** `<carpeta_del_juego>/mods/skins/` *(o `%MH3_USER_DIR%\mods\skins\`)*
- **Android:** `/storage/emulated/0/MH3/mods/skins/`

Una vez dentro del juego, abre el **Baúl de Objetos** → **`Armadura Superp.`** → pestaña **Skins** para seleccionar y equipar tu modelo `.glb` en vivo.
