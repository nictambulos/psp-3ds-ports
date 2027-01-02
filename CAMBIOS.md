# Cambios / Changes

## v0.4-beta (2 de enero de 2027)

- **El instalador de Windows ya pone las cinemáticas** de los dos juegos, con los subtítulos de God of War. Antes las dejaba fuera y el
  juego las saltaba. Es lo que más tarda; hay una casilla para quitarlas.

**English.** The Windows installer now converts the movies of both games, with God of War's subtitles. It used to leave them out.
It is the longest step; there is a box to untick.

## v0.3-beta (1 de enero de 2027)

**God of War: Ghost of Sparta**

- **Kratos ya no se pone negro o pálido de golpe.** Cuando el juego iba cargado se apagaban dos de sus tres luces, y la niebla. Ahora
  se quedan siempre.
- **Cierres en las peleas:** la protección de la v0.2 solo vigilaba un aviso, y en una Old 3DS falló otro. Ahora vigila todos: el que
  ya no existe se salta y el equivocado se corrige, y queda apuntado en `log.txt`. **La causa sigue sin conocerse.**

**Los dos juegos:** logos nuevos para el menú HOME, dibujados para este port.

**English.** God of War: Kratos no longer goes dark or pale at once (two of his three lights, and the fog, were switched off under load);
the protection against crashes in fights now watches every listener, not one. Their cause is still not known. Both: new HOME menu logos.

## v0.2-beta (1 de enero de 2027)

**Windows**

- **Ya no hace falta devkitPro.** `PSP-Recomp-3DS.exe` lleva dentro su propio compilador: se abre, se elige la ISO y fabrica el juego.
  Las cinemáticas siguen quedando fuera en Windows.
- Si un paso falla, dice con qué código.

**Los dos juegos**

- Old 2DS: no se apaga la luz de la pantalla de abajo, que allí es la misma que la de arriba. Sin probar en una.
- New 3DS: no se usa la caché grande, que podía mezclar modelos viejos y nuevos. Sin probar en una.
- El juego espera a que el chip gráfico acabe la imagen antes de reutilizar su memoria.
- Si el juego se cierra, `log.txt` guarda dónde y con qué memoria.

**God of War: Ghost of Sparta**

- **Arreglados los personajes rotos o invisibles.** El programa gráfico usaba una bandera que el propio chip cambia. Solo se veía en
  consolas reales, no en emuladores. Falta confirmarlo en una.
- **Cierre con los primeros golpes:** se detecta la entrada equivocada que lo causaba y se repara. **No se sabe por qué se estropea** y no
  se ha podido repetir fuera de la consola de quien avisó, así que no está confirmado. Si se cierra, manda `log.txt`.

---

**English.** Windows: devkitPro is **no longer needed**, the .exe has its own compiler inside (movies are still left out).
Both games: the light stays on on an Old 2DS and the big cache is off on a New 3DS (neither tried on one), the game waits for the graphics
chip before it reuses its memory, and a crash writes where and why to `log.txt`. God of War: **broken or invisible characters fixed**, and
the wrong entry behind the **crash on the first hits** is now found and repaired. Its cause is not known and it never happened outside the
reporter's console, so neither fix is confirmed on hardware yet: if it closes, please send `log.txt`.

## v0.1-beta (31 de diciembre de 2026)

Primera versión. / First version.
