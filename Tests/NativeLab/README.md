# Laboratorio Metal e Vulkan per macOS ARM64

La copia di lavoro è separata dai sorgenti di Ready. Il laboratorio compila i singoli file modificati e mantiene i risultati in `Results/`. Il test CPU usa dati sintetici. Il test di Cyberpunk usa la copia macOS già installata, i normali controlli del launcher e il servizio GPU firmato. Non scarica giochi e non modifica driver, autorizzazioni o installazioni Windows.

## Uso quotidiano

Esegui i comandi **nella cartella privata del laboratorio** su SSD.

| Comando | Risultato |
|---|---|
| `./lab cpu -n 80` | Misura la preparazione di dieci buffer per 158,375 MiB con modifiche sparse su uno ogni cinque cicli, senza launcher e senza GPU. |
| `./lab cpu -n 80 --profile` | Registra anche i dettagli dei buffer. Il primo trasferimento di inizializzazione è fuori dai tempi del CSV. |
| `./lab test` | Verifica in parallelo comandi, eventi e coerenza con trasporto simulato, timer, sensori e rapporti. |
| `./lab build` | Compila il client ARM64 e firma la sola libreria del laboratorio. |
| `./lab apple` | Esegue il test di heap, alias e letture del renderer con il dispositivo Vulkan di sviluppo su GPU Apple. |
| `./lab cyberpunk` | Aggiorna il client se necessario e avvia Cyberpunk con il renderer già installato e la Vega 64. |
| `./lab renderer --test` | Costruisce il solo renderer e verifica i test Rust. Senza `--test` esegue soltanto la build. |
| `./lab stage` | Prepara il renderer in una copia privata di Ready, ne verifica il requisito di firma e convalida tutta la copia. |
| `./lab stage --host LIBRERIA` | Aggiunge alla copia privata anche `libReadyLauncherUI.dylib` ricostruita e rifirma il bundle con la stessa identità. Serve dopo una modifica al codice host. |
| `./lab vega` | Esegue sulla Vega 64 un piccolo client Metal fuori schermo con owner, renderer e driver reali. Con `--client` sceglie il programma, con `--pyrowave` attiva il codificatore. Nessun gioco e nessuna finestra. |
| `./lab cyberpunk --local-renderer` | Usa l'ultima copia del renderer verificata con `stage`. Dopo una modifica al renderer ripetere `renderer` e `stage`. |
| `./lab benchmark --local-renderer` | Avvia il gioco con l'argomento ufficiale `-benchmark`, senza le scadenze della prova breve, e controlla i nuovi `summary.json` e `frames.csv`. |
| `./lab report CARTELLA` | Ricalcola i rapporti di una prova già registrata. |
| `./lab title --client NOME` | Esegue un titolo di prova sulla GPU del Mac. Vedi [Renderer nel processo del gioco](#renderer-nel-processo-del-gioco). |
| `./lab stage-in-process --modern` | Prepara l'app privata con il renderer nel processo del gioco. |
| `./lab benchmark --in-process` | Esegue il benchmark con il renderer nel processo del gioco. |
| `./lab compare CARTELLA CARTELLA` | Affianca due benchmark con le stesse impostazioni. |
| `./lab sync REPOSITORY` | Aggiorna i sorgenti del laboratorio da un checkout. |

### Profili del benchmark acquisiti dal menu

Per impostazioni diverse per scheda, seleziona il preset nel menu del gioco e
disattiva upscaling, generazione dei fotogrammi e ray tracing. Dopo aver chiuso
il gioco, salva il JSON delle impostazioni in una cartella privata del
laboratorio. Aggiungi `benchmark-profiles.json` nella radice del laboratorio.
I percorsi degli snapshot devono essere relativi e rimanere nel laboratorio.

```json
{
  "schema": 1,
  "cards": {
    "amd": {"snapshot": "profiles/low.json", "preset": "Low", "resolution": "1920x1080"},
    "nvidia": {"snapshot": "profiles/ultra.json", "preset": "Ultra", "resolution": "1920x1080"}
  }
}
```

La risoluzione è facoltativa e, se omessa, viene usata quella dello snapshot.
Per un elenco dinamico, aggiungi `resolution_index` solo se conosci l'indice sul
sistema di prova. Il rapporto controlla la risoluzione e le opzioni effettive.
Se il gioco indica Custom e i campi coincidono, conserva le metriche e registra
`custom verified fields`. Il laboratorio ripristina le impostazioni originali
dopo il rilascio della sessione GPU. In assenza del file opzionale rimane
disponibile il confronto con la configurazione di riferimento, incluso
`--setting` per le prove diagnostiche.

Il file principale del client è `NativeEmbedding/ReadyNativeMetal.m`. Il trasporto è in `NativeEmbedding/ReadyNativeTransport.c`. Il renderer è in `Engine/NativeGames/`. Le modifiche restano nel laboratorio fino al trasferimento esplicito nei sorgenti principali.

Il test CPU usa le dimensioni della cattura osservata sulla Vega, una sequenza sintetica di scritture e il codice reale di preparazione dei buffer. Non simula le prestazioni del gioco. Il test Apple verifica la traduzione su un dispositivo locale senza accedere alla eGPU.

### Prova del gioco

Prima di avviare il gioco, lascia libera la scheda selezionata e scegli PyroWave per il ritorno verso il Mac. Il benchmark con `--local-renderer` può convivere con la sola finestra inattiva di una copia diversa di Ready avviata senza argomenti. Il timer verifica il percorso e la discendenza della sessione privata. Per gli altri avvii del gioco chiudi le altre sessioni di Ready. Il laboratorio apre una finestra di Ready con una libreria di prova separata. Il tempo zero è la ricezione del primo pacchetto PyroWave decodificato con successo. Il supervisore richiede la chiusura del solo gioco tramite ReadySessionHost dopo **30 secondi**, con una scadenza di sicurezza a 59,5 secondi dalla creazione del processo. Se la scadenza arriva prima dei 30 secondi validi, la prova è indicata come incompleta e il comando termina con errore. Un marcatore numerico conferma il caricamento della libreria di sviluppo. Al termine il laboratorio verifica il rilascio della scheda e chiude normalmente la sola istanza di Ready che ha avviato.

`./lab benchmark` usa lo stesso percorso di avvio e gli stessi controlli di identità. Il supervisore attende la fine naturale del gioco e interviene soltanto se non arriva alcun fotogramma per 300 secondi. Il rapporto copre l'intervallo misurato dal benchmark, ricavato dalla durata e dalla data del nuovo `summary.json`. Durata, numero di fotogrammi e impostazioni devono corrispondere alla configurazione di riferimento.

`./lab benchmark --local-renderer --card nvidia --local-trace` avvia il benchmark in primo piano e scrive i log e le tracce in una directory privata in `/private/tmp`. Dopo il rilascio della sessione verifica i file e pubblica il risultato completo in `Results/`. Il comando stampa il percorso finale. Se il rilascio o il trasferimento falliscono, stampa il percorso della traccia temporanea e la conserva.

Le impostazioni del gioco sono confrontate con il file di riferimento prima di ogni avvio. Se il gioco le riscrive, la copia finale resta nei risultati e il file iniziale viene ripristinato. Il ripristino avviene anche dopo un errore, appena il gioco non è più in esecuzione, e non aspetta una scheda che non si libera.

Ogni prova contiene `30s.json`, `last10s.json`, i CSV per buffer, un CSV con i singoli secondi e `run.json` con le impronte dei componenti. Il conteggio delle immagini usa gli identificativi distinti ricevuti dal Mac. `distinct_payloads` conta le immagini con contenuto diverso, ricavato dal pacchetto compresso senza il contatore dei fotogrammi. `presents_confirmed` conta soltanto le conferme fisiche disponibili. I dati sono locali. Non pubblicare la cartella di lavoro, il file di configurazione o i log delle sessioni.

### Analisi offline

Da un laboratorio inizializzato, `python3 analyze_run.py Results/PROVA --segment 10 20` produce un riepilogo JSON della prova intera e dei secondi da 10 a 20. Puoi ripetere `--segment`. Il rapporto separa i tempi prima e dopo il `commit` osservato e le attese delle chiamate sincrone di allocazione. La copertura si basa sugli intervalli GPU calibrati. Il JSON contiene solo misure aggregate, senza percorsi o identificativi delle tracce.

Consulta [Analisi offline delle tracce](ANALISI_OFFLINE.md) per l’uso dal repository e i limiti delle misure. Da un laboratorio inizializzato, `python3 test_analyze_run.py` verifica il lettore con tracce sintetiche.

### Diagnostica della coda

Per misurare il passaggio dal renderer a Vulkan esegui il benchmark completo due volte dopo una modifica che invalida la cache degli shader. Escludi la prima esecuzione. Ripeti per ogni scheda con le stesse impostazioni.

```sh
./lab benchmark --local-renderer --card amd --local-trace --no-detail --env READY_NATIVE_TWIN=1 --submit-clock
./lab benchmark --local-renderer --card nvidia --local-trace --no-detail --env READY_NATIVE_TWIN=1 --submit-clock
```

Il renderer pubblica i record numerici su una coda limitata a 262.144 elementi, attiva solo quando il profiler è acceso. Un thread dedicato scrive i segmenti. Attendi la fine del processo prima di generare il rapporto. Una traccia ancora in scrittura, interrotta o con record persi viene rifiutata. I file diagnostici aggiuntivi di `--surfaces` seguono un percorso separato. Per misurare la velocità senza il costo delle sonde aggiuntive, ometti `--submit-clock` e `--surfaces`.

- `--submit-clock` salva nel quarto valore della riga 36 l'istante della notifica CPU dopo l'invio dell'ultimo segmento a Vulkan. Per un comando breve la GPU può avere già iniziato. Un valore nullo indica che la misura manca.
- `--send-large-now` chiede al runtime di anticipare l'invio di comandi con almeno 128 record quando ci sono due ricevute precedenti in sospeso. Il quarto valore della riga 31 indica che Ready ha richiesto l'anticipo. La richiesta conserva l'ordine della coda e può non avere effetto.
- `--vertex-pull` legge nello shader gli attributi compatibili a virgola mobile a 32 bit e gli interi senza normalizzazione. Mantiene il percorso precedente per gli altri formati. Confronta `--client crossings` e `--client pulldiff` con e senza questa opzione. Il secondo client segnala le differenze rispetto a Metal Apple nel riepilogo, anche quando il codice di uscita è zero.

- `--inline-receive` riporta la lettura sul thread del renderer per confrontarla con la ricezione separata. Il confronto richiede la stessa build, la stessa scheda, cache calda e le medesime opzioni di profilazione.

Le quattro opzioni sono disattivate per impostazione predefinita.

### Misure interne ai command buffer

Per analizzare gli invii con almeno 64 dispatch, aggiungi `--inplace` ai comandi di benchmark. Il renderer campiona il primo invio idoneo e poi uno ogni otto. Registra i timestamp sul flusso Vulkan già esistente. La modalità rimane spenta negli avvii normali. Richiede il renderer con la patch `ready-inplace-timestamps.patch` e la stessa versione dell'analizzatore.

```sh
./lab benchmark --local-renderer --card amd --local-trace --no-detail --env READY_NATIVE_TWIN=1 --submit-clock --inplace
python3 analyze_run.py Results/PROVA --segment 45 55
```

Sostituisci `amd` con `nvidia` per l'altra scheda. Prima di interpretare i tempi, verifica la quantità di campioni completi e il confronto con gli invii senza sonde in [Analisi offline](ANALISI_OFFLINE.md).

### Separare sincronizzazione e accessi alla memoria

Il client `syncmemory` esegue le stesse 96 operazioni di calcolo indipendenti, con e senza 95 barriere esplicite tra operazioni successive. Ripete la prova su un buffer condiviso con il Mac e su un buffer privato con gli stessi dati. In ogni configurazione esegue 4 iterazioni di riscaldamento e 16 misure in ordine bilanciato. I due insiemi di dati predefiniti sono di 32 KiB e 32 MiB. Il carico logico per invio è di 6 MiB in lettura e 192 KiB in scrittura. Il traffico fisico dipende dalle cache. La verifica separata confronta 49.152 parole con il risultato CPU per ogni configurazione.

```sh
./lab vega --client syncmemory --env READY_NATIVE_TWIN=0 -- --require-ready
./lab nvidia --client syncmemory --env READY_NATIVE_TWIN=0 -- --require-ready
```

Ripeti con `READY_NATIVE_TWIN=1` per consentire al renderer di mantenere in VRAM una copia dei buffer condivisi idonei. Il client verifica che l'input Shared abbia una mappatura diretta. La richiesta Private può comunque utilizzare memoria di sistema quando la memoria locale disponibile non basta. Il test esclude caricamento iniziale e rilettura dai tempi GPU. Le differenze riportate sono mediane delle differenze appaiate per iterazione.

Per verificare le barriere effettive nel profiler, aggiungi `--inplace` prima di `--` e, dopo `--require-ready`, usa `--kib 32768 --case private-plain` oppure `--kib 32768 --case private-barrier`. Confronta la somma di `dispatch_hazard_barriers` nelle sezioni di calcolo, divisa per il numero dei campioni completi.

La modalità `--reuse` alterna due gruppi di buffer privati per 512 dispatch dipendenti, poi copia i risultati. A ogni iterazione confronta entrambi i buffer e le aree di guardia con un riferimento CPU. Per isolare la barriera terminale, ripeti lo stesso comando aggiungendo `--separate-blit-end` prima di `--`.

```sh
./lab vega --client syncmemory --surfaces --inplace --env READY_NATIVE_TWIN=0 -- --require-ready --reuse --samples 40
./lab nvidia --client syncmemory --surfaces --inplace --env READY_NATIVE_TWIN=0 -- --require-ready --reuse --samples 40
```

### Sensori delle schede

Usa `--transfer-clock` per campionare l'intervallo attorno ai semafori della coda di trasferimento. Per interpretare i campioni GPU, le stime PCIe e le attese sul Mac consulta la [guida ai trasferimenti](ANALISI_OFFLINE.md).

`Sensors.c` crea una mappa di telemetria separata per ogni prova. L'host la consegna al solo servizio GPU dedicato con `READY_NATIVE_SENSORS_FILE`. `sensors/amd.csv` raccoglie i campioni AMD o NVIDIA sullo stesso orologio del profiler. La cadenza dipende dalla scheda. L'occupazione è il valore già mediato dalla scheda, pesato per la durata del campione. I contatori PCIe possono ritardare la lettura e si attivano con `--pcie`. Un host senza supporto per la mappa separata non produce campioni e il laboratorio lo segnala.

`--env READY_NATIVE_NOME=VALORE` passa un'opzione di sviluppo al solo gioco, per esempio `READY_NATIVE_ASYNC=0`. I dettagli per buffer si disattivano con `--no-detail` e sono spenti nel benchmark. I file del profiler ruotano ogni 128 MiB, fino a 64 segmenti per flusso.

### Firma del renderer

Il renderer Vulkan è un eseguibile interno. La prima esecuzione di `stage` crea una copia APFS privata. Le successive aggiornano solo `Contents/MacOS/ReadyNativeGPU`. Il certificato Apple Development locale deve soddisfare il requisito registrato nella firma esterna. Il comando esegue `codesign --verify --deep --strict` e ripristina il renderer precedente se il controllo fallisce. Con dipendenze, licenze, identità di firma o host incompatibili, serve il normale flusso di packaging. La build installata resta intatta. Vedere [Apple TN2206](https://developer.apple.com/library/archive/technotes/tn2206/_index.html).

## Creazione di una nuova copia

Servono macOS Apple Silicon, Python 3.11 o successivo e Xcode. Per il solo test CPU, dalla radice del repository esegui `Tests/NativeLab/lab init "$LAB"`, indicando una cartella nuova. Per il laboratorio completo servono anche il bundle di sviluppo Ready, il modulo LauncherCore già costruito, il tool di interrogazione OpenPCI, le dipendenze Rust locali e gli artefatti Vulkan e PyroWave della build di Ready. Usa percorsi assoluti. Crea su SSD una cartella di stato dedicata, separata dai dati personali.

```sh
xcrun swiftc -I "$RELEASE" -framework IOKit Tests/NativeLab/Discovery.swift \
    "$RELEASE/LauncherCore.o" -o "$STATE/LocalReading"
Tests/NativeLab/lab init "$LAB" --app "$APP" --reader "$STATE/LocalReading" \
    --query "$QUERY" --game "$MACOS_GAME_DIRECTORY" --state "$STATE" \
    --sdk "$VULKAN_SDK" --translator "$METAL2VULKAN" --cargo "$CARGO_HOME" \
    --preferences "$GAME_PREFERENCES" --reference "$REFERENCE" \
    --engine "$ENGINE_BUILD" --nv-archive "$NV_ARCHIVE" --frameworks "$READY_BUILD"
```

`MACOS_GAME_DIRECTORY` contiene Cyberpunk2077.app. `GAME_PREFERENCES` è la cartella con `UserSettings.json` e `benchmarkResults`. `REFERENCE` contiene `config.json` e `summary.json` della prova di confronto. `STATE/test-library` deve essere la libreria di prova inizializzata per quel solo titolo. Il lettore usa LauncherCore per l'importazione locale se la libreria non esiste. `VULKAN_SDK` deve avere la directory sorella `pyrowave`. `ENGINE_BUILD` è la cartella dei risultati del motore e `NV_ARCHIVE` l'archivio fissato di open-gpu-kernel-modules. Servono per il proprietario della scheda e per il client. `READY_BUILD` contiene i framework degli store per i test del launcher. La compilazione del renderer usa il lock e le patch di Ready in modalità offline. I percorsi di questa macchina restano solo in `local.json`.

## Renderer nel processo del gioco

In questo percorso il renderer e il driver Vulkan di Linux lavorano dentro il processo del gioco. Il proprietario della scheda resta un processo separato. Il gioco è quello originale: non collega nulla di Ready e la sua firma non cambia. Il driver viene tradotto prima dell'avvio da `ready-elf-aot`, perché macOS può azzerare x18 in questi processi e non consente di creare codice al loro interno.

### Titoli di prova

`Tests/NativeBench/TitleProbe` contiene quattro piccoli programmi Metal senza alcun riferimento a Ready: `flow`, `descriptors`, `heap` e `window`. Sono compilati come un gioco, con l'SDK corrente, macOS 15.5 come versione minima, hardened runtime e i soli due permessi che un gioco deve avere per accettare la libreria. Il Makefile rifiuta un programma con un simbolo di Ready.

| Comando | Dove disegna | Che cosa prova |
|---|---|---|
| `./lab title --client window` | GPU del Mac, da solo | Il programma è corretto. È il riferimento. |
| `./lab title --client window --hosted` | GPU del Mac | La libreria iniettata e il canale delle immagini, in un host nascosto. |
| `./lab title --client window --in-process` | GPU del Mac | Anche il renderer nel processo, nella sua variante di sviluppo. Senza scheda, servizio e driver tradotto. |
| `./lab vega --in-process --client window` | Vega 64 | L'intero percorso, dalla porta del servizio al driver tradotto. `nvidia` per l'altra scheda. |

Nelle prove con `--hosted` e `--in-process` non compare alcuna finestra. Il titolo `window` scrive il numero di ogni fotogramma nell'immagine come blocchi bianchi e neri, seguiti dal complemento. L'host nascosto li rilegge anche dopo PyroWave, conta le immagini diverse e rifiuta quelle spezzate o fuori ordine. Con `-- --abrupt` il titolo termina senza chiudere nulla e con lavoro ancora in corso. Il laboratorio chiude il servizio della scheda solo dal suo ingresso e non gli invia mai segnali. Se non termina entro un minuto, lo segnala e lo lascia lavorare. Con una scheda, `heap` accetta `-- --card` per le prove che la GPU del Mac non supera.

### Preparare l'app privata

```sh
./lab stage-in-process --modern --host "$LIBRARY"
```

Il comando compila le parti cambiate e pubblica una copia privata e firmata di Ready in `Runtime/InProcess/Modern`. L'app originale viene soltanto letta. `LIBRARY` è `libReadyLauncherUI.dylib` compilata da questi sorgenti. Serve la prima volta e dopo una modifica al launcher.

| Parte | Sorgenti | Posto nell'app |
|---|---|---|
| Renderer | `Engine/NativeGames` | `Frameworks/ReadyNativeLocal.dylib` |
| Client | `Engine/Backend` | `Frameworks/ReadyModernGPUClient.dylib` |
| Traduttore | `Engine/NativeGames/aot` | `Helpers/ready-elf-aot` |
| Proprietario | `Engine/Backend/SharedLKL` | `Helpers/ReadyGPUOwner` |
| Host di sessione | `SessionHost` | `ReadySupport/Build/ReadySessionHost` |
| Libreria iniettata | `NativeEmbedding` | Fuori dall'app, in `Build/`. Ready la prende dal laboratorio. |

Una parte viene compilata di nuovo soltanto se cambia il contenuto dei suoi sorgenti e firmata soltanto se cambia il risultato. Senza modifiche il comando non compila e non firma. Il sigillo esterno copre oltre 4 GB e `codesign` li rilegge tutti. Tra una prova e l'altra usa `--quick`, che firma e controlla le sole parti cambiate e lascia il sigillo precedente. L'esecuzione successiva senza `--quick` lo rinnova.

La nuova copia viene costruita accanto a quella in uso, controllata e scambiata in un solo passo. Un errore lascia intatta la copia precedente. Il controllo confronta ogni voce del sigillo con quella dell'app originale e ammette differenze solo nelle parti elencate. Se un programma della copia in uso è ancora in esecuzione, il comando si ferma prima di sostituirla. Se una sorgente manca, il messaggio inizia con `missing component`. `--stand-in PARTE=FILE` serve ai test del laboratorio. Un'app con un sostituto non avvia giochi.

Al termine il driver di ciascuna scheda viene tradotto in `Runtime/InProcess/Aot`. Il laboratorio rilegge ogni libreria tradotta senza usare lo strumento che l'ha scritta. Confronta la descrizione e tutti i byte con i file del driver presenti nell'app. Il numero di istruzioni diverse deve essere quello dichiarato.

`./lab sync "$REPO"` porta nel laboratorio i sorgenti di un checkout. I file uguali mantengono la data, così viene ricompilato soltanto ciò che cambia. I file sostituiti o tolti restano in `tmp/replaced-DATA`, perché una modifica può esistere soltanto nel laboratorio. Per un laboratorio creato prima di questo comando usa, dal checkout, `Tests/NativeLab/lab sync "$REPO" --lab "$LAB"`.

### Benchmark del gioco

```sh
./lab benchmark --in-process --card amd --local-trace --no-detail --env READY_NATIVE_TWIN=1
```

Prima dell'avvio il laboratorio verifica l'app privata e le sue parti, il launcher, la libreria iniettata, la traduzione del driver della scheda scelta, l'ABI e i permessi del gioco. Elenca tutti i problemi insieme e, se ne trova, non avvia nulla. Il launcher riceve `READY_NATIVE_IN_PROCESS=1` e deve rifiutare l'avvio se non può usare questo percorso. Il laboratorio usa sempre l'host di sessione dell'app che avvia, quindi i due percorsi si possono alternare senza altri passaggi.

### Prove del percorso

Al termine il laboratorio confronta fonti indipendenti e scrive `route-evidence.json`. Una fonte mancante vale come una fonte in disaccordo.

| Fonte | Che cosa deve dire |
|---|---|
| Timer della sessione, o host nascosto | Il PID del gioco avviato |
| Risultato della sessione di Ready | Lo stesso PID, il percorso, la scheda e l'uscita regolare del proprietario |
| Servizio della scheda | La porta aperta, lo stesso PID ammesso e poi terminato, in quest'ordine |
| Renderer | Lo stesso PID, la scheda richiesta, una sola apertura e nessun errore segnalato |
| Tracce `.rnp` | Tutte dello stesso PID e intere, comprese quelle del frontend e del renderer, con la riga 22 che indica un renderer nel processo |
| Elenco dei processi del kernel | Nessun `ReadyNativeGPU` e il proprietario in un processo proprio per tutta la vita del gioco |
| Ricevute | Ogni invio completato, in ordine e senza errori. Il conto del renderer e quello della traccia devono coincidere |
| Ready o host nascosto | Le immagini ricevute |

Un'esecuzione con due processi non supera mai questo controllo, e una con un solo processo non passa per il percorso separato. `./lab verify-benchmark-route "$RUN" --in-process` ripete il confronto su una prova salvata senza modificarla.

Cyberpunk 2077 termina quasi sempre con lo stato 134, per un errore nei suoi distruttori dopo il benchmark. In quel caso il renderer non può scrivere il proprio resoconto finale. Le ricevute vengono allora contate nella traccia, che deve contenere i completamenti in ordine e senza buchi, e lo stato viene riportato come avviso. Anche una scheda persa chiude il gioco in questo modo: un invio fallito, o senza risposta da più di un secondo, fa rifiutare la prova. Un gioco che termina per un errore può invece perdere le ultime righe ancora in memoria: il controllo accetta fino a 256 righe mancanti, soltanto alla fine. La traccia del renderer può interrompersi dopo l'intervallo misurato. Se si interrompe prima, il rapporto viene rifiutato.

### Costi per fotogramma e confronto

Ogni benchmark salva `frame-costs.json`. `./lab costs "$RUN"` lo ricalcola.

- **Misurati.** Il tempo di processore viene dai conti del kernel per processo e per thread, letti ogni mezzo secondo da `Processes.c`. I thread sono raggruppati in base al nome: thread di rendering, altri thread del renderer, thread del driver, thread che inviano comandi Metal e tutti gli altri. Si aggiungono gli orologi di thread del frontend e del renderer, le attese e i byte trasferiti per tipo.
- **Stimati.** Gli intervalli a orologio delle singole fasi, che comprendono ogni interruzione del thread. Le chiamate del driver durante la codifica non sono visibili separatamente e il rapporto lo dichiara.

I due gruppi restano separati e non vengono mai sommati. Il rapporto riporta anche le librerie tradotte, quelle prese dalla cache e le istruzioni sostituite.

```sh
./lab compare "$RUN_SEPARATO" "$RUN_NEL_PROCESSO"
```

Il confronto affianca due benchmark. Se differiscono per scheda, impostazioni del gioco, opzioni del motore o diagnostica, si rifiuta ed elenca le differenze. Il percorso del renderer è l'unica impostazione che può cambiare.

## Suite di regressione

```sh
python3 Tests/NativeLab/suites.py --lab "$LAB" --out "$OUT"
python3 Tests/NativeLab/suites.py --lab "$LAB" --out "$OUT2" --compare "$OUT/results.json"
```

Lo script esegue in gruppi paralleli i test del client, del renderer, della traduzione ARM64, dei rapporti, del servizio simulato, della libreria ospitata e del launcher. Le prove che misurano pochi millisecondi vengono eseguite da sole alla fine. Stampa una tabella con esito, numero di test e durata. Con `--compare` indica le regressioni e i test scomparsi. Una suite senza i propri strumenti o sorgenti risulta `not run`. Nessuna suite apre una scheda esterna. I sorgenti vengono letti da una copia in `LAB/Checkout`.
