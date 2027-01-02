# El celular como mando de Wii (prueba)

El celular se sostiene acostado, como un volante, y ezyemu recibe su movimiento y sus botones. El mando de
Xbox sigue funcionando a la vez.

## Preparar (una vez)

- `pip install aiohttp`
- En el celular: Opciones de desarrollador > **Depuración inalámbrica**, con la PC y el celular en la misma red.
- Emparejar: «Vincular dispositivo con código» y, en la PC, `adb pair <dirección:puerto> <código>`. Ese puerto es
  distinto del que muestra la pantalla principal. `adb` está en `%LOCALAPPDATA%\Android\Sdk\platform-tools`.

## Jugar

1. `adb connect <dirección:puerto>` (los de la pantalla principal; el puerto cambia cada vez que se activa), o un cable USB
2. `python tools/phone_remote/server.py`, que también hace `adb reverse tcp:8080 tcp:8080` y lo repite si el celular se
   desconecta y vuelve
3. En Chrome del celular: `http://localhost:8080`, y tocar la pantalla.
4. Abrir el juego en ezyemu y tocar A en el celular. Con **Mando de Wii: Automático** (Ajustes > Imagen) lo detecta solo,
   también con el juego ya abierto, en los juegos que se juegan con el mando de lado y en los que aceptan el de GameCube,
   como Mario Kart Wii. En los de Nunchuk hay que elegir **Celular**.

Tiene que ser `localhost`: Chrome no da el movimiento a una página `http://` de otra dirección.

## Cómo funciona

`index.html` → WebSocket → `server.py` → UDP en 127.0.0.1:26761 → `src/frontend/phone_remote`. Nada queda abierto a la
red. El emulador contesta cada mensaje con la vibración; la página muestra la ida y vuelta, y el servidor la imprime cada
segundo (`game`: mediana hasta el juego, `game95`: percentil 95).

Pruebas: `python tools/phone_remote/test_server.py`.
