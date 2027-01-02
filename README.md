# EzyNintendo

Emulador para Windows de **Game Boy, Game Boy Color, Game Boy Advance, Nintendo 64, GameCube y Wii**.

**[⬇ Descargar EzyNintendo para Windows](https://github.com/Ezy01v1/EzyNintendoEmulator/releases/latest/download/EzyNintendo.zip)**

No trae juegos: usa las copias de los tuyos.

## Cómo descargarlo y jugar

1. Pulsa **Descargar** aquí arriba. Se baja un archivo llamado `EzyNintendo.zip`.
2. Haz clic derecho en el archivo y elige **Extraer todo**. No lo abras desde dentro del ZIP, porque le faltarían archivos.
3. Entra en la carpeta `EzyNintendo` y abre **`ezyemu.exe`**. No hay que instalar nada.
4. Pulsa **Elegir carpeta**, entra en la carpeta donde tienes tus juegos y pulsa **X** (en el mando o en el teclado) para usarla.
5. Elige un juego y pulsa **A** en el mando, o **Enter** en el teclado.

![Primera pantalla: elige tu carpeta de juegos](docs/images/first-run.png)

> **Si Windows muestra un aviso azul**, es porque el programa no está firmado. Si lo descargaste de esta página, pulsa **Más información** y luego **Ejecutar de todas formas**.

> **No uses el botón verde «Code» para jugar**, ni los archivos «Source code». Eso descarga el código del programa, no el programa.

## Qué necesitas

- Windows 10 u 11 de 64 bits.
- Una tarjeta gráfica compatible con Direct3D 11.
- Para GameCube y Wii, un procesador rápido.
- Un mando de Xbox es lo más cómodo, pero también funciona con el teclado.

## Archivos que reconoce

| Consola | Archivos |
|---|---|
| Game Boy y Game Boy Color | `.gb` `.gbc` |
| Game Boy Advance | `.gba` |
| Nintendo 64 | `.z64` `.v64` `.n64` |
| GameCube y Wii | `.iso` `.gcm` `.wbfs` |

Si los tienes comprimidos en ZIP o RAR, extráelos antes. Algunas copias de Wii están cifradas, igual que el disco: el programa te avisa y te dice qué hacer.

## Controles

**Con mando:** para pausar, pulsa **View** y **Menu** (los dos botones pequeños del centro) a la vez. Los botones se cambian en **Ajustes > Mando**.

**Con teclado:**

| | Game Boy / GBA | Nintendo 64 | GameCube |
|---|---|---|---|
| A / B | X / Z | Z / X | Z / X |
| Start | Enter | Enter | Enter |
| Select | Retroceso | | |
| Cruceta | Flechas | Flechas | Flechas |
| Palanca | | I J K L | I J K L |
| L / R | A / S (solo GBA) | A / S | A / S |
| Z | | Q | Q |
| X / Y | | | C / V |
| Botones C o palanca C | | T F G H | T F G H |

**Esc** pausa el juego y **F11** pone o quita la pantalla completa. Para los juegos de Wii conviene usar un mando.

## Si algo no va bien

- **No abre o falta un archivo:** extrae otra vez todo el ZIP y abre `ezyemu.exe` desde la carpeta extraída.
- **No aparece un juego:** mira que su archivo sea de los de la tabla y pulsa **Ajustes > Carpetas > Buscar juegos nuevos ahora**.
- **Va lento:** baja la nitidez en **Ajustes > Imagen**. No todos los juegos funcionan igual de bien.
- **No guarda:** la carpeta de los juegos no puede ser de solo lectura. Las partidas de Wii se guardan en `%APPDATA%\ezyemu`; las demás, junto a cada juego.

Si sigue fallando, [cuéntalo aquí](https://github.com/Ezy01v1/EzyNintendoEmulator/issues) con el juego, tu procesador y tu tarjeta gráfica.

## Internet

El programa descarga las carátulas de tus juegos de un sitio público ([libretro-thumbnails](https://github.com/libretro-thumbnails)). Se apaga en **Ajustes > General > Buscar portadas en internet**.

## Compilarlo tú mismo

Solo hace falta si quieres cambiar el programa. Necesitas Git, CMake 3.25 o más nuevo y Visual Studio 2022 con las herramientas de C++.

```powershell
git clone https://github.com/Ezy01v1/EzyNintendoEmulator.git
cd EzyNintendoEmulator
cmake --preset default
cmake --build --preset release
```

El programa queda en `build/default/src/frontend/Release/ezyemu.exe`.

---

Nintendo no tiene relación con este programa. Las licencias de los programas de otras personas que usa vienen en la carpeta `licencias` del ZIP.
