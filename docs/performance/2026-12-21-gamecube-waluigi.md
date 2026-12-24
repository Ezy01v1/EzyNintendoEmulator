# GameCube · Rendimiento en Waluigi Stadium, 21 de diciembre de 2026

La meta con filtro 8× requiere **47,95 campos/s** para el 80 % de velocidad y comprobar por separado que las imágenes distintas llegan cada 33,33 ms o menos. La mejor pasada de esta comparación tardó 40,41 ms por campo. Hay que recuperar **19,55 ms de media** y reducir los intervalos largos. Conservaría el hilo de dibujo y concentraría el trabajo de CPU en las transiciones entre bloques y las escrituras a GX.

## Comparación con el mismo ejecutable

Mario Kart Double Dash USA, demo automática, NTSC entrelazado, campos 4601–5250. Release x64 del lanzador, SHA-256 `72A9F03B01F739D4CC227DA3FEF1D2C632792223DCA066F112F8279D23B726F4`. Dos procesos consecutivos a prioridad inferior a la normal, primero con `--gc-dual-core` y después sin esa opción. Ambos usaron `--cpu-jit --gc-idle-skip --gc-anisotropic --gc-benchmark 4600 650`. En ambos cambiaron las 650 imágenes antes de la interfaz. El contador mide presentaciones de campos y diferencias de píxeles.

| Modo de GX | Campos/s | Velocidad | Media | Mediana (ms) | p95 (ms) | p99 (ms) | Máx. (ms) | En 33,33 ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Hilo de dibujo | 24,75 | 41,29 % | 40,41 ms | 39,34 | 51,39 | 67,80 | 113,39 | 33/650 |
| Síncrono | 20,69 | 34,51 % | 48,34 ms | 48,93 | 57,76 | 65,65 | 84,92 | 0/650 |

El hilo de dibujo aventajó al modo síncrono en los tres tramos de 250, 250 y 150 campos (24,41 / 24,82 / 25,22 frente a 19,71 / 22,22 / 20,05). En conjunto supuso 7,93 ms menos por campo y un 19,63 % más de rendimiento. Esa ventaja ya está incluida en la referencia de 40,41 ms. El p99 y el peor intervalo fueron mayores con dos hilos. Una pasada por modo deja abierta la causa de esos picos. El mismo ejecutable había dado 24,07 campos/s y p99 de 58,64 ms en `window49.log`.

Las trazas locales están en `build/gc/gekko-speed/`, archivos `research49-dual.log` y `research49-single.log`. Los dos registros de error quedaron vacíos. La medición incluye SDL, el depurador y la comprobación de imágenes del benchmark. Para medir el coste de presentación, cronometrar por separado la conversión del XFB, la subida con SDL, el dibujo de interfaz y la presentación en el mismo proceso.

## Dónde se va el trabajo de Gekko

Diferencias de los contadores acumulados de `avx49.log` entre 4600 y 5250 divididas por 650, con traza de PC desactivada.

| Por campo | Media |
|---|---:|
| Instrucciones contabilizadas | 8.108.100 |
| Omitidas en esperas comprobadas | 4.869.315 |
| Ejecutadas en cadenas JIT | 3.189.292 |
| Pasos restantes, incluidos eventos de CPU | 49.493 |
| Bloques contabilizados | 412.701 |
| Bloques con 0 a 2 instrucciones retiradas | 77.152 |
| Enlaces rápidos | 355.124 |

El JIT ya cubre el **98,47 % de las instrucciones que quedan tras saltar esperas**. Es una proporción de trabajo emulado. El contador incluye operaciones que llaman a funciones C++ y bucles de mantenimiento de caché agrupados. Los 7,73 pasos nativos por bloque dan una idea de la frecuencia de despacho. El 18,69 % de los bloques retira como mucho dos instrucciones. La diferencia entre bloques y enlaces incluye entradas, bucles y salidas de distintos tipos. Un contador propio permitiría distinguir los fallos de tabla.

Para explorar los tirones, dividí la carrera en 13 intervalos de 50 campos. Calculé el tiempo mediante las fechas de escritura de los BMP consecutivos de `wide46`, `thread47rel`, `cache48` y `avx49`, y promedié cada intervalo entre esas cuatro corridas. Entre 4951 y 5000 se observaron 34,75 ms por campo, 66.296 bloques cortos y 36.784 pasos restantes. Entre 5051 y 5100 se observaron 43,47 ms, 83.312 bloques cortos y 55.938 pasos restantes. Los registros individuales de GX también muestran 38.509 vértices en el campo 5000 y 66.897 en el 5100. La escena cambia junto con la carga de CPU. Estas muestras incluyen capturas e instrumentación y sirven para elegir dónde investigar. Para atribuir el p99 hacen falta tiempos por campo en la ventana.

## Perfil simultáneo de CPU y GX

Ejecuté `ezy_gc_runner` de Release, idéntico por SHA-256 a `avx49.exe`, con D3D11 por hardware, los mismos ajustes de emulación de dos hilos, `--trace 0 --fields 5250 --stats-every 100 --profile cpu.csv --profile-from 4601 --gx-profile-from 4601 --screenshot race.bmp --screenshot-every 50 --screenshot-from 4300 --dump-end`. En `build/gc/gekko-speed/research49/` están los datos. Frente a `avx49`, `gc_run_diff` confirmó los 53 registros, 20 BMP periódicos y el BMP final. También coincidieron los contadores JIT y las cinco líneas de estado final examinadas.

| Tiempo medido en el productor | ms/campo | Qué incluye |
|---|---:|---|
| Cadenas JIT con trabajo | 20,95 | 34.985 cadenas por campo, unas 91 instrucciones por cadena, incluidas compilación, ejecución y avance de eventos |
| Intentos JIT con cero instrucciones | 0,74 | 2.960 intentos por campo |
| Pasos interpretados que completan una ráfaga | 14,32 | Incluyen 13,79 ms en el procesador de comandos GX |
| Resto de instrucciones interpretadas en RAM | 3,09 | Incluyen escrituras que dejan una ráfaga parcial |
| Interrupción o ejecución fuera de RAM | <0,01 | 14.782 pasos en el tramo completo |

El perfilador añade trabajo al medir cada cadena y cada paso interpretado. Estos tiempos sirven para localizar costes dentro del runner. La velocidad de juego se mide en las pasadas de ventana. Las 2.478.593 ráfagas contabilizadas coinciden en número con las llamadas a `run_cp`. Dentro de este último se midieron 6,06 ms de copias, incluidos 4,30 ms de espera en `Map`. También se midieron 2,32 ms de lectura de vértices, 1,74 de texturas y 0,84 de encolado. Los 1,29 ms de vaciado de cola pueden solaparse con otros contadores. Sumar los tiempos inclusivos contaría trabajo dos veces.

Los sitios de `stb` y `stw` que completaron alguna ráfaga reunieron **18.833.283 ejecuciones interpretadas**. En esos sitios, al excluir los pasos que completaron una ráfaga quedan 17.143.188 ejecuciones y 1,73 ms por campo. La dirección de instrucción identifica un candidato, y para conocer el destino de cada acceso hay que registrar su dirección de datos. El beneficio indirecto podría venir de mantener viva la cadena. El trío de direcciones 0x800C1F84, 0x800C1F88 y 0x800C1F8C se ejecutó 606.837 veces cada una. Sirve para verificar el perfil. El código debe optimizar la operación general.

La primera medición dentro del JIT debería distinguir despachador, código traducido, llamadas auxiliares y compilación. Un ahorro hipotético de 5 ns por enlace rápido equivaldría a 1,78 ms por campo. Esta escala justifica investigar también las operaciones ejecutadas dentro de cada bloque.

## Qué tendría que mejorar para alcanzar el 80 %

El perfil histórico `avx49` sin ventana tardó 39,59 ms por campo. De ese tiempo, 14,33 ms transcurrieron en `run_cp` y 25,26 ms fuera, incluidos Gekko, planificación, otros dispositivos, capturas e instrumentación. Las 16 copias gráficas por campo consumieron 5,78 ms dentro de `run_cp`, con cuatro `Map` de textura y uno de XFB que sumaron 3,83 ms. El hilo de dibujo trabajó en paralelo. Sus 6,73 ms de transformación, 0,83 de ensamblaje y 3,42 de dibujo se solapan con el productor.

| Escenario matemático sobre esa corrida | ms/campo | Velocidad NTSC |
|---|---:|---:|
| Perfil original | 39,59 | 42,1 % |
| Ocultar las cinco esperas de lectura al completo | 35,76 | 46,7 % |
| Reducir a la mitad todo el tiempo exterior a `run_cp` | 26,96 | 61,9 % |
| Reducir a la mitad el tiempo exterior y ocultar las cinco esperas | 23,13 | 72,1 % |
| Presupuesto para el 80 % | 20,85 | 80,0 % |

Estos cálculos mantienen fijos los demás costes para mostrar la escala del problema. Si el tiempo exterior se redujera a 12,63 ms, quedarían **8,22 ms para el procesador gráfico y el resto de la presentación**. Incluso en ese escenario haría falta reducir unos 2,28 ms adicionales de `run_cp` después de ocultar las cinco esperas, más el coste de la ventana. Una CPU más rápida también puede empezar a esperar más al hilo de dibujo. Volver a medir tras cada cambio.

## Experimentos en orden de prioridad

### 1. Hacer menos trabajo por transición del JIT

El [despachador](../../src/core/gc/gekko/gekko_dispatch.cpp) verifica en cada destino rápido la etiqueta, los requisitos, el plazo y los bytes de código. La dirección del sucesor anterior solo precarga datos. `probe38.log` registró un 85,28 % de repeticiones del último destino entre 16,16 millones de transiciones en una versión anterior. El ensayo `link38` añadió una consulta mediante función al final de cada bloque y quedó en 22,66 frente a 22,69 campos/s. Probaría una modificación distinta del código generado, con dos fases independientes.

1. Clasificar las salidas en plazo agotado, bucle, etiqueta equivocada, requisitos, código cambiado y acceso fuera de RAM. Muestrear por separado el generador, el despachador y los auxiliares. Probar la continuación de un salto directo frecuente dentro de la misma página con una salida precisa en cada frontera. El generador ya conserva hasta dos continuaciones condicionales cortas. Evitar crecer innecesariamente en rutas poco frecuentes. [Seguimiento de saltos en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/PowerPC/Jit64/Jit_Branch.cpp)
2. Medir si compensa validar por página. Reutilizar [CodePages](../../src/core/jit/code_pages.hpp), [BlockCache](../../src/core/jit/block_cache.hpp) y el patrón de [notificación de escrituras de N64](../../src/core/n64/cpu/cpu_bus.hpp). Al invalidar, retirar también las entradas del despacho rápido y los enlaces hacia el código afectado. Mantener el control de eventos, la traducción y las condiciones de entrada. [Enlace e invalidación en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/PowerPC/JitCommon/JitCache.cpp)

Primero ejecutaría la detección por página en modo de comprobación junto a la comparación de bytes. Registrar cualquier caso de bytes distintos en una página considerada limpia. Cubrir accesos directos del intérprete, JIT, transferencias múltiples y cuantizadas, bus, DMA de DI, DSP, EXI y caché bloqueada, FIFO y destinos de copias EFB/XFB. El [backend x64](../../src/core/jit/x64_backend.cpp) consulta la página inicial en `note_ram_write`. Un par de ocho bytes que empieza en el desplazamiento 4092 también puede cambiar la siguiente. Incluir una prueba donde solo la segunda página contiene código. Comparar el coste añadido a todas las escrituras con el ahorro en los saltos.

### 2. Reducir el coste de las salidas hacia GX

En [GekkoJit::memory](../../src/core/gc/gekko/gekko_jit.cpp) el acceso rápido comprueba MEM1. Una escritura al puerto gráfico termina en el intérprete. [Memory::write_io](../../src/core/gc/memory.cpp) entrega los bytes a [GxFifo::write](../../src/core/gc/gx_fifo.cpp), que al reunir 32 bytes escribe memoria, actualiza los punteros y ejecuta el procesador de comandos. El patrón de optimizar escrituras conocidas al puerto también aparece en [Dolphin para x64](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/PowerPC/Jit64Common/EmuCodeBlock.cpp#L598-L613).

- Contar por dirección de instrucción las escrituras que realmente llegan al puerto, el tamaño y cuántas completan una ráfaga. Distinguir el tiempo en el intérprete del tiempo en `run_cp`.
- Probar primero `stb` y `stw` con traducción y permisos comprobados, cuando la escritura cabe en el espacio disponible y deja la tubería por debajo de 32 bytes. Mantener el mismo búfer y orden big-endian. La instrucción que alcance o cruce el límite vuelve por la ruta actual antes de escribir. Así conserva excepciones, cambios de punteros, interrupciones y efectos gráficos una sola vez.
- Verificar acumulaciones de 31, 32 y 33 bytes, reinicio del FIFO, cambio de mapeo y salida por evento. Medir si se alargan las cadenas sin penalizar las escrituras normales a RAM. Una instrucción que completa una ráfaga puede incluir milisegundos de GX que seguirán siendo necesarios.

### 3. Conservar más valores en registros

El JIT materializa registros enteros modificados antes de comprobar accesos y saltos. Para las rutas frecuentes probar escrituras diferidas a la salida de error, aprovechando las operaciones por salida de la representación intermedia. Comprobar que cada salida parcial expone exactamente el prefijo retirado. En flotantes, distinguir llamadas de aritmética, `pack_single` y transferencias cuantizadas. La ruta de pares ya usa SSE2. El siguiente ensayo sería emitir directamente la conversión más frecuente y conservar valores entre operaciones compatibles, verificando signos, valores diminutos, NaN, FPSCR, registros solapados y cambios de GQR. [Transferencias por pares en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/PowerPC/Jit64/Jit_LoadStorePaired.cpp)

### 4. Quitar esperas gráficas del camino de la CPU

- **Copias EFB y XFB.** Medir el intervalo entre emitir cada copia y el primer acceso al destino. Probar varias texturas de lectura en rotación cuando haya trabajo independiente entre ambos. Conservar el contenido en el momento de la copia antes de cualquier borrado. Resolver conflictos por filas, formato y paso de memoria ante lectura, escritura parcial, DMA, carga de texturas y presentación VI. El backend ya agrupa regiones y reutiliza lecturas. El ensayo anterior con espera activa empeoró el p95. [Copias diferidas de Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/VideoCommon/TextureCacheBase.cpp#L2202-L2278) y [guía de rendimiento](https://dolphin-emu.org/docs/guides/performance-guide/)
- **Tiempos reales de GPU.** Recoger marcas D3D11 con pares de consultas de tiempo dentro de un intervalo válido, leer resultados varios campos después y registrar por separado la espera de CPU en `Map`. Esto permite distinguir carga de GPU, dependencia inmediata y trabajo del controlador. [Consultas de Direct3D 11](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_query)
- **Vértices y texturas.** Contar formatos VCD/VAT por vértice y alternancias. El [lector](../../src/core/gc/gx/vertex_loader.cpp) recuerda el último formato. Si hay alternancia repetida, probar una caché pequeña por descriptor y especializar el recorrido más frecuente. Conservar índices de descarte y última normal. Para texturas, medir bytes comparados y esperas al crear o reciclar recursos. La [cola](../../src/core/gc/gx/draw_queue.hpp) ya solapa transformación y dibujo. Antes de ampliar sus 16 posiciones, separar espera por cola llena y vaciados por copia, textura, token y fin de campo. [Gestión de lectores de vértices de Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/VideoCommon/VertexLoaderManager.cpp#L213-L224)

### 5. Encontrar el origen de los picos de más de 60 ms

El [backend D3D11](../../src/core/gc/gx_d3d11/d3d11_backend.cpp) compila cada shader de píxel en el primer dibujo que usa su clave y lo conserva en memoria. Registrar por campo el número de claves nuevas y el tiempo de generación, compilación y creación. Si coincide con los picos, comparar con una segunda pasada usando bytecode precargado, con clave que incluya el código fuente generado, perfil de compilación y opciones. Si el coste aparece en la cola aunque las claves se repitan, seguir el trabajo que impide vaciarla. Los picos también deben comprobarse con la instrumentación apagada.

## Criterio para incorporar un cambio

Comparar una variable cada vez, en Release y orden A–B–B–A con el mismo filtro y prioridad, sin compilaciones simultáneas. Registrar tiempos por campo y las imágenes distintas, además del promedio, p95, p99 y máximo. Para los picos correlacionar compilaciones de bloques y shaders, fallos de textura, esperas de cola, copias, VI y SDL en el mismo campo. Repetir la validación en una carrera larga y otro circuito. Comprobar con [gc_run_diff](../../tools/gc_run_diff/README.md) los contadores y las imágenes, y con las pruebas de Gekko el estado de CPU en salidas parciales, interrupciones y código reescrito. Si cambia el backend compartido, comprobar también N64.

## Fase 4 del JIT de GameCube

Se generó código x64 para convertir los registros de punto flotante al escribir en MEM1. `stfs` usa una ruta separada para exponentes de 874 a 896. `psq_st` en formato flotante conserva el signo al reducir valores diminutos a cero y usa SSE2 cuando almacena ambos componentes. El JIT incrementa una sola vez la generación de cada página escrita, incluso al guardar ocho bytes dentro de la misma página.

### Prueba aislada de escrituras

Se compiló el mismo bucle con los fuentes anteriores y nuevos de Gekko y el backend x64. Cada bloque contiene ocho escrituras a la misma página y un salto de retorno. Se usaron operandos normales, validación de escrituras activa y orden A–B–B–A. Se descartó la primera ronda de cada proceso. La tabla muestra la mediana de diez rondas por versión, de unos 40 millones de escrituras cada una, incluido el coste del bucle.

| Instrucción | Antes (ns) | Después (ns) | Reducción del tiempo |
|---|---:|---:|---:|
| `stfs` | 6,28 | 3,51 | 44,0 % |
| `psq_st` de un componente | 6,19 | 3,11 | 49,8 % |
| `psq_st` de dos componentes | 7,58 | 3,98 | 47,4 % |

### Verificación

- Las 13 suites principales pasaron en Release x64 con enlace completo. La nueva prueba diferencial cubre ambos signos de los 2048 exponentes de doble precisión, los tres formatos y el cruce entre dos páginas.
- La demo sin ventana hasta el campo 5250 coincidió con las fases 1–3 en 53 filas de contadores, 20 capturas periódicas, la captura final y cinco líneas del estado final. El código generado pasó de 39.314.656 a 42.093.800 bytes (+7,1 %), sin vaciar la caché.
- Con perfil de GX, el tiempo entre las capturas 4600 y 5250 dio aproximadamente 26,12 campos/s frente a 26,22 en la pasada histórica. Una pasada de cada versión en momentos distintos sirve como referencia aproximada.

### Comparación en ventana

Las dos primeras pasadas de la referencia con el mando conectado dieron 23,09 y 31,75 campos/s. Solo cambiaron 608 y 606 de las 650 imágenes. Se conservaron en `before1.log` y `before2.log`, fuera de la serie controlada. Para las cuatro mediciones siguientes se filtraron los mandos mediante la variable de SDL `SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT=0xFFFF/0xFFFF` solo en los procesos de prueba. Se mantuvieron la prioridad inferior a la normal y las opciones `--cpu-jit --gc-dual-core --gc-idle-skip --gc-anisotropic --gc-benchmark 4600 650`. Cada pasada comienza con un proceso nuevo.

| Pasada | Campos/s | Velocidad | p50 ms | p95 ms | p99 ms | Máx. ms | Imágenes distintas | A tiempo (≤33,33 ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| A1 · Fases 1–3 | 24,75 | 41,28 % | 40,04 | 47,53 | 62,23 | 75,00 | 650 | 32 |
| B1 · Fase 4 | 24,65 | 41,12 % | 40,20 | 46,86 | 54,96 | 80,50 | 650 | 12 |
| B2 · Fase 4 | 24,57 | 40,99 % | 40,11 | 49,01 | 63,23 | 114,04 | 650 | 24 |
| A2 · Fases 1–3 | 24,22 | 40,40 % | 40,99 | 48,03 | 57,61 | 79,26 | 650 | 7 |

Al dividir 1300 campos entre el tiempo total de cada versión, la referencia dio 24,48 campos/s (53,1106 s) y la fase 4 dio 24,61 campos/s (+0,54 %). La diferencia de 0,13 campos/s es menor que la variación de 0,53 entre las dos pasadas de referencia. La primera pareja favoreció a A y la segunda a B. Con estos datos la mejora global sigue sin confirmarse. Tampoco se observa una mejora consistente en los percentiles o en la entrega puntual (39 imágenes en A y 36 en B).

Las dos pasadas de la fase 4 tardaron 52,8265 s en presentar 1300 campos (40,64 ms por campo). Los tramos de 250, 250 y 150 campos dieron 24,08 / 25,62 / 24,08 y 24,26 / 25,88 / 23,10 campos/s. Solo 36 de las 1300 imágenes llegaron en 33,33 ms o menos. El presupuesto medio para el 80 % es 20,85 ms y faltan 19,78 ms por campo. El siguiente experimento debería separar el coste de las transiciones de bloques y el de las esperas de GX en los mismos campos de la carrera.

Los archivos locales están en `build/gc/gekko-speed/phase4/`. El ejecutable A tiene SHA-256 `60FCBC16C249A71F93566D20D2ED44A815FF1E1D9B4954EC6BE138A78606835A` y el B `62EC5234B421B03BC7A373DF1137ED8D6F214FC8AA1111073BBF4D2805F6F44D`. Los archivos `A1.log`, `B1.log`, `B2.log` y `A2.log` registran la presentación. La prueba aislada está en `stores.cpp`, con resultados en `old1.log`, `new1.log`, `new2.log` y `old2.log`.

## Fase 5: copias gráficas asíncronas (experimental, `--gc-async-copies`)

Una sonda que protegía las páginas de destino mostró, en los campos de carrera examinados (hasta el 4650), 16 copias por campo. La copia XFB y una RGB565 de 200×120 no tuvieron lectores antes de ser reemplazadas (sin contar la presentación, que el runner no hace). Tres copias a media escala (A8, RGB565 y profundidad RG8) las leyó la caché de texturas entre 0,1 y 1 ms después. Las once de profundidad de 2×2 ocupan menos de una página y la sonda no pudo observarlas.

Con la opción activa la GPU calcula la copia, sus páginas de MEM1 quedan protegidas y el primer acceso a los datos escribe los bytes exactos. La caché de texturas puede usar la copia residente en GPU. Un acceso a datos vecinos en la misma página se ejecuta como paso único, hasta 32 por página y copia.

### Exactitud

Frente a la fase 4 coincidieron las 21 capturas, los contadores por campo y el estado final hasta el campo 5250. Las pruebas comparan texels, texturas y MEM1 con la ruta de CPU en WARP. La prueba manual `hardware deferred copies match the CPU` pasó en la RX 570.

### Ventana, A–B–B–A con el mismo ejecutable

SHA-256 `42811305B0C751AD808FDED6CE527DF00723BA6BF35361B7B91D5342B4CC7E59`. B añade `--gc-async-copies`. Mismas opciones, prioridad y filtro de mandos que en la fase 4.

| Pasada | Campos/s | Velocidad | p50 ms | p95 ms | p99 ms | Máx. ms | En 33,33 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| A1 síncrono | 20,73 | 34,58 % | 44,62 | 68,77 | 107,08 | 209,20 | 15/650 |
| B1 asíncrono | 24,95 | 41,63 % | 38,42 | 53,85 | 74,33 | 168,36 | 87/650 |
| B2 asíncrono | 23,36 | 38,97 % | 40,70 | 57,23 | 79,23 | 277,96 | 44/650 |
| A2 síncrono | 24,52 | 40,90 % | 40,53 | 48,30 | 58,98 | 99,34 | 19/650 |

En conjunto A dio 22,46 campos/s y B 24,13 (+7,4 %), pero las dos pasadas de A difieren en 3,79 campos/s, más que la diferencia entre modos. A2 supera a la media de B. **No se confirma una mejora.** Sin ventana, el tramo 4600–5250 duró 25 s en la fase 4 y 28 s con esta versión (una pasada de cada una, resolución de 1 s).

### Por qué no se nota

En la pasada sin ventana, `efb_copy` bajó de 6,55 a 0,43 ms por campo, pero aparecieron 2,27 ms de espera al leer copias tras un fallo de página. De 19.635 copias, 14.443 acabaron en MEM1. Hubo 205.793 fallos de página, 200.010 de ellos junto a una copia y no en ella: son datos del juego que comparten la primera o la última página. Un registro de los accesos en el inicio de la carrera, antes del paso único, no mostró ninguno dentro de los bytes copiados. El siguiente cambio tiene que evitar proteger esas páginas compartidas.

### Segunda versión: bordes sin proteger (2026-12-22)

Las copias que contienen al menos una página completa solo protegen sus páginas interiores. Los bordes, que comparten página con datos del juego, se escriben con el resto o en el segundo fin de campo. Un byte del borde que haya cambiado desde la copia se conserva. La caché de texturas y el VI piden el rango exacto antes de leer. **Límite conocido:** hasta entonces, una lectura del juego, un DMA o una lectura de vértices en esos bordes ve los bytes anteriores. Las copias menores de una página siguen protegidas por completo.

Sin ventana coincidieron con la fase 4 las 21 capturas, los contadores y el estado final hasta el campo 5250. El tramo 4600–5250 duró 20 s frente a 25 s. `run_cp` pasó de 15,51 a 7,28 ms por campo, y las esperas de lectura de 4,42 a 1,11. En toda la pasada, 5.045 texturas salieron de la GPU (antes 1.731) y 10.660 copias llegaron a MEM1 (antes 14.443).

En ventana, A–B–B–A con el mismo ejecutable, SHA-256 `28B6A84B97E54FFD47978B1CE54EA5449EC254AA873666866571E7E147BA1E1C`:

| Pasada | Campos/s | Velocidad | p50 ms | p95 ms | p99 ms | Máx. ms | En 33,33 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| A1 síncrono | 25,14 | 41,94 % | 38,53 | 52,36 | 67,17 | 189,78 | 79/650 |
| B1 asíncrono | 28,75 | 47,96 % | 34,62 | 41,55 | 48,90 | 73,92 | 245/650 |
| B2 asíncrono | 29,61 | 49,40 % | 33,34 | 41,58 | 49,57 | 72,20 | 322/650 |
| A2 síncrono | 26,92 | 44,91 % | 37,29 | 44,53 | 52,36 | 77,86 | 148/650 |

En conjunto, 26,00 → 29,17 campos/s (+12,2 %), de 38,46 a 34,28 ms por campo. Las dos pasadas B superan a las dos A en los tres tramos y en todos los percentiles. Para el 80 % faltan 13,4 ms por campo. Solo se probó esta demo.

**Compilación.** Con LTCG incremental `ezy_gc_tests` falló en seis comprobaciones ajenas al cambio. Con el mismo código, tras borrar los `.iobj`/`.ipdb` y enlazar con `_LINK_=/LTCG`, pasaron las 13 suites. Medir solo con enlaces completos.

## Fase 6: lectura de vértices (2026-12-22)

Los formatos están muy concentrados. Hasta el campo 4800, casi todos los vértices usan índices de 16 bits, posición XYZ flotante y, como mucho, una normal (s16 o flotante), un color RGBA8888 y una coordenada s16. El formato cambia poco entre llamadas, así que una caché de formatos mayor no ayudaría. [vertex_loader.cpp](../../src/core/gc/gx/vertex_loader.cpp) tiene ahora un bucle por combinación. Los demás formatos siguen en el lector general.

En un banco aislado, el tiempo por vértice bajó de 16,5–27,3 a 12,9–17,9 ns (−22 a −40 %). En la carrera sin ventana, `load_vertices` pasó de 2,45 a 2,21 ms por campo (una pasada de cada versión). Una prueba compara cada bucle con el lector general, incluidos vértices omitidos y errores al final de MEM1. Las 21 capturas, los contadores y el estado final coincidieron con la fase 4.

No se trasladó la transformación a la GPU. El hilo de dibujo ocupa unos 10,6 ms por campo en paralelo y el productor solo lo espera unos 1,5.

## Fase 7: tirones (2026-12-22)

`--gc-field-log archivo.csv`, junto con `--gc-benchmark`, registra por campo el tiempo de emulación, imagen, subida, interfaz y presentación, y los shaders, bloques JIT, texturas y esperas de ese campo. En los campos 4601–5250:

- Los diez campos más lentos (51,0–80,4 ms) contienen todos algún shader de píxel nuevo. En el tramo aparecieron quince, de unos 12 a 19 ms cada uno.
- Después vienen ráfagas de bloques JIT nuevos, de 6 a 7 ms.
- SDL no causa tirones: 0,15 ms de subida y 0,27 de presentación de media. Obtener la imagen del XFB cuesta 2,68 ms por campo de forma constante.

Los shaders compilados se guardan ahora en disco y se crean al arrancar ([shader_cache.hpp](../../src/core/gc/gx_d3d11/shader_cache.hpp)). La clave es el HLSL generado más la versión del compilador. Por defecto el archivo es `gc-shaders.bin` en la carpeta `ezyemu` del usuario. `--gc-shader-cache <archivo|off>` lo cambia o lo desactiva. **La primera vez que aparece un efecto el tirón sigue ocurriendo.**

### Ventana, orden C–A–B–B–A–C

C es la fase 5 (`28B6A84B…`). A y B son el mismo ejecutable de la fase 7 (`3F86CCBA98CDDE4B81EBE59001900FED19910748303D50652848845A63A7D1CE`), con la caché de shaders desactivada y ya llena. Todas usan `--gc-async-copies`.

| Pasada | Campos/s | Velocidad | p50 ms | p95 ms | p99 ms | Máx. ms | En 33,33 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| C1 fase 5 | 28,55 | 47,63 % | 34,69 | 40,95 | 50,34 | 75,82 | 237/650 |
| A1 sin caché | 28,54 | 47,61 % | 34,64 | 41,42 | 49,40 | 75,04 | 237/650 |
| B1 con caché | 28,72 | 47,92 % | 34,60 | 40,49 | 44,57 | 59,86 | 248/650 |
| B2 con caché | 28,77 | 48,00 % | 34,65 | 40,87 | 43,82 | 48,72 | 248/650 |
| A2 sin caché | 28,53 | 47,59 % | 34,73 | 41,21 | 48,77 | 74,86 | 235/650 |
| C2 fase 5 | 27,94 | 46,61 % | 35,42 | 41,91 | 50,73 | 74,78 | 190/650 |

La caché baja el p99 de unos 49 a 44 ms y el máximo de 75 a 49–60 ms en las dos parejas. La velocidad media apenas cambia: 28,24 (C), 28,53 (A) y 28,74 (B) campos/s. La ganancia de la fase 6 en ventana (+1,0 %) es menor que la diferencia entre C1 y C2, así que no queda confirmada ahí.

Con estas fases el objetivo de 30 imágenes por segundo estables y el 80 % no se alcanzaba. Faltaban unos 13,9 ms por campo (ver la fase 8). Candidatos: el tiempo de las cadenas JIT, los 2,68 ms de convertir el XFB en la CPU y los 2,45 ms de esperas por las copias de profundidad de 2×2.

## Fase 8: imagen en la GPU, JIT y trabajo gráfico en cola (2026-12-23)

Un muestreo del hilo principal en la carrera (un muestreador temporal, fuera del repositorio) repartió así los 32,35 ms por campo sin ventana: unos 10 ms en pasar de un bloque JIT a otro, unos 4 ms en funciones C++ de coma flotante y unos 3,4 ms en esperas al hilo de dibujo o a la GPU. El resto era trabajo del juego y del procesador de comandos.

- **Imagen final.** Si lo que muestra el VI es exactamente una copia XFB pendiente, la GPU la decodifica a una textura compartida que SDL dibuja directamente. Imagen y subida bajan de unos 2,8 a 0,35 ms por campo. Solo con `--gc-async-copies` y `--gc-anisotropic`; en cualquier otro caso se usa la ruta anterior.
- **Enlaces entre bloques.** Cada salida salta directamente al bloque siguiente a través de una tabla por número de bloque. Las ramas condicionales tienen dos salidas fijas y los bucles no vuelven a C++. Quien escribe sobre código compilado (marcas cada 32 bytes) invalida sus bloques en ese momento, así que un salto ya no compara etiquetas ni generaciones. Una escritura nativa sobre código la ejecuta el intérprete.
- **Coma flotante.** Sumas, productos y sus variantes fusionadas, simples, dobles y por pares, y las comparaciones se generan en línea. NaN, infinitos, valores diminutos, empates y otros modos de redondeo siguen llamando a la función exacta. FPRF se calcula al salir del código nativo.
- **FIFO gráfico.** El código nativo escribe en el búfer de 32 bytes y solo sale para completar una ráfaga.
- **Código caliente y frío separados.** Los caminos raros van a otra zona de memoria. Afecta también al JIT de N64.
- **Cola de dibujo.** Copias, borrados y texturas nuevas se encolan en orden detrás de los dibujos en vez de vaciar la cola. La cola pasa de 16 a 512 trabajos. El hilo de dibujo recoge sin esperar las copias de profundidad de 2×2.
- **Texturas.** No se comparan los bytes de una textura si nadie ha escrito en sus páginas.

Sin ventana, por campo: 32,35 → 22,69 ms con la imagen, el JIT y el FIFO → 18,85 ms con la separación del código y la cola (una pasada con muestreo de cada versión). Los enlaces más cortos por sí solos no redujeron el tiempo (22,89 ms): lo que costaba era traer el código a la caché.

### Verificación

En cada versión, incluido el ejecutable final, coincidieron con la fase 6 las 21 capturas, los contadores y el estado final hasta el campo 5250. Pasaron las 13 suites principales, en Release con enlace completo y en Debug, y, a mano, las pruebas de copias en la RX 570. Dos pruebas nuevas comparan el JIT con el intérprete: 200 programas aleatorios de bloques enlazados que se reescriben entre sí y 18.000 operaciones de coma flotante con valores límite, bit a bit.

### Ventana, F–H–H–F

F es la fase 7 (`3F86CCBA…`) y H esta versión (`5A1EDF76…`, commit `5604a7d`). Mismas opciones que en la fase 7.

| Pasada | Campos/s | Velocidad | p50 ms | p95 ms | p99 ms | Máx. ms | En 33,33 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| F1 fase 7 | 29,20 | 48,72 % | 34,12 | 39,97 | 44,47 | 50,05 | 275/650 |
| H1 fase 8 | 52,40 | 87,42 % | 18,52 | 23,92 | 29,05 | 68,72 | 649/650 |
| H2 fase 8 | 52,76 | 88,02 % | 18,51 | 23,74 | 28,18 | 32,67 | 650/650 |
| F2 fase 7 | 29,17 | 48,67 % | 34,22 | 40,98 | 45,05 | 49,70 | 279/650 |

De 29,19 a 52,58 campos/s (+80 %), es decir, de 34,26 a 19,02 ms por campo. **Se cumplen el 80 % de velocidad y las 30 imágenes por segundo en esta demo**: 1299 de 1300 imágenes llegaron en 33,33 ms o menos. En H1 hubo un campo de 68,72 ms que no se repitió en H2 y cuya causa no se investigó.

Límites: solo se ha medido la demo de Waluigi Stadium, con `--gc-async-copies`, y siguen vigentes los límites de la fase 5. No se ha probado en otros circuitos ni en una carrera jugada.

En H una imagen cuenta como distinta si es una copia nueva, no por comparación de píxeles.

## Fase 9: hilos gráficos y velocidad completa (2026-12-23)

Objetivo: el 100 % (59,94 campos/s, 16,68 ms por campo), y no solo en la demo de Waluigi Stadium. La demostración automática del juego da tres escenas más, que se miden en la misma pasada: el vídeo de introducción (campos 700–3300), una segunda carrera (7200–8900) y una carrera a pantalla partida (10000–11700), con unos 157.000 vértices por campo frente a los 50.000–67.000 de Waluigi (4300–6100).

- **Caché bloqueada.** El vídeo de introducción escribe unos 204.000 `psq_st` por campo en la caché bloqueada, y cada uno salía al intérprete. Las cargas y los almacenamientos a esa zona, `dcbz` y las sumas con acarreo ya son nativos.
- **Ráfagas del FIFO.** El almacenamiento que completa una ráfaga de 32 bytes llama al procesador de comandos sin salir del código nativo. Un error o una interrupción paran el bloque en la instrucción exacta.
- **Hilo de comandos.** Un hilo interpreta los comandos gráficos (`GxFifo::start_thread`). El Gekko solo espera donde podría notar la diferencia: fin de dibujo, avisos (tokens), copias del EFB, accesos a los registros CP y PE y final de campo.
- **Dos hilos de preparación.** Cada uno lee, transforma, ensambla y empaqueta lotes independientes. El hilo de dibujo solo copia y envía. La transformación usa SSE2 y da los mismos bits que la escalar.
- **Dibujo indexado y compacto.** Cada vértice se sube una vez y solo con las coordenadas de textura que lee el sombreador.
- **Segunda vista de MEM1.** La protección de páginas de las copias aplazadas no afecta a los otros hilos. Un acceso junto a una copia se ejecuta a mano en el manejador, con su ancho real; antes se suponían 32 bytes y se esperaba a la GPU sin necesidad.
- **Bloques JIT.** Ya no se compila un bloque por cada instrucción alrededor de un evento: de unas 180.000 traducciones a 30.000, sin vaciados de caché. Los bloques siguen tras más saltos condicionales. `mtmsr` de interrupciones, divisiones y la llamada al sistema del SDK son nativas.
- **Prioridad.** Con `--gc-dual-core`, ezyemu pide prioridad superior a la normal.

Sin ventana, ms por campo (una pasada muestreada de cada versión, con el equipo tranquilo):

| Escena | Antes | Después |
|---|---:|---:|
| Introducción | ~55 | 19–20 |
| Waluigi Stadium | 18,9 | 13,4 |
| Segunda carrera | 25,9* | 13,8 |
| Pantalla partida | 40,6* | 16,8 |

\* Con las ráfagas y la caché bloqueada ya nativas; antes no se había medido.

Se probaron y se retiraron, por no dar una ganancia medible: retrasar la escritura de los registros enteros hasta las salidas del bloque, y reservar un núcleo para el hilo principal (que empeoraba). Recompilar los bloques en uso para juntarlos en memoria tampoco cambió nada.

### Verificación

- 39 capturas y los contadores de los campos 100 a 10200 iguales a los de las fases 6 y 8, en las tres carreras.
- 13 de 13 suites en Release, con enlace completo, y en Debug, y las pruebas de copias en la RX 570. Pruebas nuevas: máquina con y sin hilos, transformación escalar y vectorial, caché bloqueada y valores cuantizados, acceso a mano, dos hilos sobre las mismas páginas, e interrupciones y errores dentro de una ráfaga.

### Ventana

1300 campos presentados tras el calentamiento, a ritmo real. H es la fase 8 (`201009b1…`), L el commit final salvo un cambio en la medición, y M (`edeb9630…`) el final.

| Pasada | Campos/s | Velocidad | p95 ms | p99 ms | Máx. ms | En 33,33 ms |
|---|---:|---:|---:|---:|---:|---:|
| H, Waluigi | 43,6† | 72,8 % | 30,0 | 36,8 | 3805† | 1269/1300 |
| M1, Waluigi | 59,82 | 99,8 % | 17,9 | 19,6 | 27,9 | 1300/1300 |
| M2, Waluigi | 59,78 | 99,7 % | 18,0 | 21,5 | 28,8 | 1300/1300 |
| L, segunda carrera | 59,46 | 99,2 % | 19,4 | 22,2 | 36,3 | 1298/1300 |
| L, pantalla partida | 58,70 | 97,9 % | 19,2 | 21,2 | 44,3 | 1297/1300 |
| M, pantalla partida | 57,85 | 96,5 % | 20,0 | 22,5 | 40,5 | 1299/1300 |
| L, introducción | 50,74 | 84,6 % | 20,9 | 21,8 | 45,0 | 898/900 |

† Sin contar una pausa de 3,8 s: la medición escribía su progreso en el disco cada 500 campos. Ya no lo hace durante la parte medida.

El equipo tenía otros programas en uso (la fase 8 dio 87–88 % la noche anterior y 72,8–77,6 % este día), así que las cifras solo se comparan entre sí. Con otros programas gastando casi 3 de los 4 núcleos, pasadas intermedias bajaron al 88–97 %. El emulador usa unos 2,35 núcleos.

Límites: la pantalla partida no tiene margen y la introducción no llega. No se ha medido una carrera jugada con el mando. Lo que el juego cambie en MEM1 sin sincronizarse con el GX puede llegar a comandos anteriores, como en la consola. Siguen vigentes los límites de las copias asíncronas (fase 5).
