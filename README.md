<p align="center"><img src="port/docs/ps3/banner.png" alt="SM64DS PS3" width="100%"></p>

<h3 align="center">Super Mario 64 DS on your PlayStation 3, with your own cartridge.</h3>
<p align="center">Not an emulator. 60 pictures a second. Made for the controller.</p>
<p align="center"><b>English</b> &nbsp;·&nbsp; <a href="#español">Español</a></p>

## How it works

**The game is not included.** You bring the `.nds` file of your own European cartridge, and the PS3
reads the game from it:

<p align="center"><img src="port/docs/ps3/first-start-en.png" alt="Pick a language, wait a few seconds, play" width="100%"></p>

1. **Copy two files to your PS3:** the `.pkg` from [Releases](../../releases) and your `.nds`. With
   webMAN MOD (FTP), both go to `/dev_hdd0/packages/`. A USB stick (FAT32) works too.
2. **Install** the `.pkg` from the Package Manager. The PS3 needs custom firmware or HEN.
3. **Start the game** and pick a language. It finds your `.nds`, checks it, copies it, and you play.
   That takes seconds and happens only once.

What runs is the game's own code: [decompiled](https://github.com/tangosdev/sm64ds-decomp) by its
fans, made into a [PC game](https://github.com/tangosdev/sm64ds-pc-port) by Tango, and built here for
the PS3.

## What you get

<table>
<tr><td>⭐</td><td nowrap><b>60 pictures a second</b></td><td>Measured on a real PS3. The DS played its levels at 30.</td></tr>
<tr><td>🖼️</td><td nowrap><b>HD picture</b></td><td>The 3D has 16 times the pixels of the DS, or more on a wide screen. <i>New in 1.1</i></td></tr>
<tr><td>🎮</td><td nowrap><b>Made for the controller</b></td><td>Walk with the left stick, move the camera with the right one. No stylus needed.</td></tr>
<tr><td>🌍</td><td nowrap><b>Five languages</b></td><td>English, French, German, Italian and Spanish.</td></tr>
<tr><td>💾</td><td nowrap><b>Easy to update</b></td><td>Install the new package over the old one. Your save stays.</td></tr>
<tr><td>🔒</td><td nowrap><b>Private</b></td><td>Your copy is checked on the console itself. Nothing is sent anywhere.</td></tr>
<tr><td>📦</td><td nowrap><b>No game data</b></td><td>Not in this repository, not in the package. Every build is checked for it.</td></tr>
</table>

<details>
<summary><b>Controls</b></summary>

| PS3 | Game | | PS3 | Game |
|---|---|---|---|---|
| Left stick | Walk, run | | R2 | Crouch |
| Right stick | Camera | | L2 | Camera behind the character |
| ✕ | Jump, choose | | L1, R1 | Turn the camera |
| ○ | Attack, back | | R3 | Change the kind of camera |
| □ | Run | | △ | Look around |
| START | Pause and options | | | |

Every button can be changed in the options.
</details>

<details>
<summary><b>Good to know</b></summary>

- Only the **European** version works (`.nds`, 16 MB, SHA-1 `1367529f2cb23e76ef295cb1727333ae8f0a6cd7`).
- The game keeps a copy of its own of your `.nds`. Afterwards you can delete the one in `packages`.
- Tried on one real console (HEN, firmware 4.91) and in RPCS3. Every level and minigame starts and
  runs in the test build for a PC, but only a part of the game has been played on a console so far.
- It stops for a moment when you catch a star, because it saves, and when some conversations open.
- To see it in HD, use an HDMI or component cable and set the PS3's video output to 720p or more. The
  menus and numbers on top keep the DS's own pixels.
- **Draw distance** in the options shows things from further away. 1.5x still runs close to 60; 4x does not.
- There is no VS mode: it needs a second console.
</details>

## Unofficial

Not made or supported by Tango, Nintendo or Sony. Please report problems of the PS3 version here,
not to the PC project. Nearly all of this is the work of the people in [CREDITS.md](CREDITS.md); the
licence is MIT, like the original's. To build it yourself: [port/wasm/README.md](port/wasm/README.md).
The PC version's page: [README-PC.md](README-PC.md).

<br>

---

<h2 id="español" align="center">Español</h2>
<h3 align="center">Super Mario 64 DS en tu PlayStation 3, con tu propio cartucho.</h3>
<p align="center">No es un emulador. 60 imágenes por segundo. Hecho para el control.</p>

## Cómo funciona

**El juego no viene incluido.** Tú pones el archivo `.nds` de tu propio cartucho europeo y la PS3 lee
el juego de ahí:

<p align="center"><img src="port/docs/ps3/first-start-es.png" alt="Elige un idioma, espera unos segundos y juega" width="100%"></p>

1. **Copia dos archivos a tu PS3:** el `.pkg` de [Releases](../../releases) y tu `.nds`. Con webMAN MOD
   (FTP), los dos van a la carpeta `/dev_hdd0/packages/`. También sirve una memoria USB (FAT32).
2. **Instala** el `.pkg` desde «Administrar archivos PKG». La PS3 necesita custom firmware o HEN.
3. **Abre el juego** y elige un idioma. Encuentra tu `.nds`, lo comprueba, lo copia y a jugar. Tarda
   segundos y solo pasa una vez.

Lo que se ejecuta es el propio código del juego: [descompilado](https://github.com/tangosdev/sm64ds-decomp)
por sus fans, convertido por Tango en un [juego de PC](https://github.com/tangosdev/sm64ds-pc-port) y
compilado aquí para la PS3.

## Qué ofrece

<table>
<tr><td>⭐</td><td nowrap><b>60 imágenes por segundo</b></td><td>Medido en una PS3 real. En la DS, los niveles iban a 30.</td></tr>
<tr><td>🖼️</td><td nowrap><b>Imagen en HD</b></td><td>El 3D tiene 16 veces los píxeles de la DS, o más en pantalla ancha. <i>Nuevo en la 1.1</i></td></tr>
<tr><td>🎮</td><td nowrap><b>Hecho para el control</b></td><td>Caminas con el stick izquierdo y mueves la cámara con el derecho. Sin lápiz táctil.</td></tr>
<tr><td>🌍</td><td nowrap><b>Cinco idiomas</b></td><td>Español, inglés, francés, alemán e italiano.</td></tr>
<tr><td>💾</td><td nowrap><b>Fácil de actualizar</b></td><td>Instala el paquete nuevo encima del anterior. Tu partida se conserva.</td></tr>
<tr><td>🔒</td><td nowrap><b>Privado</b></td><td>Tu copia se comprueba en la propia consola. No se envía nada a ninguna parte.</td></tr>
<tr><td>📦</td><td nowrap><b>Sin datos del juego</b></td><td>Ni en este repositorio ni en el paquete. Cada versión se revisa para confirmarlo.</td></tr>
</table>

<details>
<summary><b>Controles</b></summary>

| PS3 | Juego | | PS3 | Juego |
|---|---|---|---|---|
| Stick izquierdo | Caminar, correr | | R2 | Agacharse |
| Stick derecho | Cámara | | L2 | Cámara detrás del personaje |
| ✕ | Saltar, elegir | | L1, R1 | Girar la cámara |
| ○ | Atacar, volver | | R3 | Cambiar el tipo de cámara |
| □ | Correr | | △ | Mirar alrededor |
| START | Pausa y opciones | | | |

Todos los botones se pueden cambiar en las opciones.
</details>

<details>
<summary><b>Conviene saber</b></summary>

- Solo funciona la versión **europea** (`.nds`, 16 MB, SHA-1 `1367529f2cb23e76ef295cb1727333ae8f0a6cd7`).
- El juego guarda su propia copia de tu `.nds`. Después puedes borrar la que está en `packages`.
- Probado en una consola real (HEN, firmware 4.91) y en RPCS3. Todos los niveles y minijuegos arrancan
  y funcionan en la versión de prueba para PC, pero en una consola solo se ha jugado una parte.
- Se detiene un instante al atrapar una estrella, porque guarda la partida, y al abrirse algunos diálogos.
- Para verlo en HD, usa un cable HDMI o de componentes y pon la salida de video de la PS3 en 720p o más.
  Los menús y los números de encima conservan los píxeles de la DS.
- La **Distancia visual** (en las opciones) muestra las cosas desde más lejos. A 1.5x sigue cerca de
  60; a 4x, no.
- No hay modo VS: necesita una segunda consola.
</details>

## No es oficial

Ni Tango, ni Nintendo, ni Sony lo han hecho ni lo respaldan. Si algo falla en la versión de PS3,
cuéntalo aquí y no en el proyecto de PC. Casi todo esto es trabajo de las personas de
[CREDITS.md](CREDITS.md); la licencia es MIT, como la del original. Para compilarlo:
[port/wasm/README.md](port/wasm/README.md) (en inglés). La página de la versión de PC:
[README-PC.md](README-PC.md).

<p align="center"><sub>Super Mario 64 DS is by Nintendo. · Super Mario 64 DS es de Nintendo.</sub></p>
