# Ready · un kernel LKL, più client con ICD propri

Stato del 17 dicembre 2026. Su NVIDIA il multiprocesso nativo **funziona per client arm64 nativi, per Wine ARM64 con FEX, per Wine x86-64 e per la libreria di Ready sul monitor della scheda**. Ogni processo ha il proprio ICD e `VkDevice`, con una sola acquisizione OpenPCI e un solo driver kernel. Con Wine x86-64 vale per ogni processo del titolo, compreso il gioco avviato dal suo launcher ([ogni processo il suo driver](#wine-x86-64-ogni-processo-il-suo-driver)). Wine gira sempre fuori da Ready. La libreria e un gioco sono clienti dello stesso owner nello stesso momento. Su AMD (Vega 64) lo stesso schema è provato, sul Mac e sul monitor della scheda ([AMD](#amd)).

Le etichette usate qui sono quattro. **Hardware**: misurato sulla RTX 2080 Ti. **Simulazione**: provato con processi reali, senza GPU. **Sorgenti**: dedotto dal codice fissato. **Aperto**: non dimostrato.

## Percorso predefinito

Con la libreria sul monitor di una scheda NVIDIA, Ready avvia un solo owner che resta aperto quanto lei ([Un owner per più programmi](#un-owner-per-più-programmi)). Ogni gioco vi entra come altro cliente, con l'immagine sul monitor o sul Mac. La libreria non si chiude:

- gioco sul monitor, menu chiuso: l'immagine del gioco va direttamente al monitor, senza copie;
- menu aperto: la libreria compone il gioco, che continua, con l'interfaccia;
- fine del gioco: torna la libreria, senza cambio di modalità.

Senza libreria sul monitor, l'owner nasce e finisce con il gioco, come nello schema qui sotto.

Con una scheda NVIDIA e l'immagine sul Mac, Ready avvia ogni gioco Windows in un processo di Wine separato. Vale per Wine ARM64 e per Wine Linux x86-64, senza opzioni da attivare.

```
Ready ── avvia ──> ReadyGPUOwner ── avvia ──> ReadyEngine: Wine, il suo ICD, il suo VkDevice
finestra, input    OpenPCI, LKL, driver kernel    gioco
```

| Processo | Possiede | Non ha |
|---|---|---|
| Ready | Finestra, interfaccia, input, credenziali degli store | La scheda, oggetti Vulkan del gioco |
| `ReadyGPUOwner` | Acquisizione OpenPCI, kernel LKL, driver kernel, budget DMA | Wine, codice del gioco |
| Wine | ICD e `VkDevice` propri, codifica PyroWave, layer del gioco | Accesso alla scheda fuori dalle richieste tipizzate |

[ReadySeparateWine.m](../Engine/Host/ReadySeparateWine.m) trasforma il processo avviato da Ready nell'owner, che avvia Wine come proprio figlio. Wine ARM64 mantiene la presentazione già esistente. Un titolo Linux gira in `ReadyEngine --linux-title-host`, disegna in un layer proprio e ne passa il nome a Ready, che lo mostra nella sua finestra. Richiesta, token dello store e canali della sessione Steam passano dal socket privato della finestra, mai da argomenti o ambiente. Ready accetta solo il proprio eseguibile, con lo stesso utente. Se Wine si chiude o si blocca, l'owner raccoglie il processo, riprende ogni risorsa e rilascia la scheda. Un segnale di chiusura all'owner passa a Wine: l'owner esce solo a scheda vuota.

Dal 18 dicembre vale anche per le schede AMD ([AMD](#amd)), con la libreria sul monitor cliente dell'owner. Resta fuori un gioco sul monitor quando la libreria è sul Mac: lì il processo di Wine possiede lui stesso la scheda (`READY_SEPARATE_WINE=own`).

[build.py](../Engine/Backend/SharedLKL/build.py) costruisce insieme owner e driver del client, che vanno sempre aggiornati insieme.

## Un owner per più programmi

`ReadyGPUOwner --service` acquisisce la scheda una volta e serve la libreria e i giochi finché Ready è aperto. I programmi entrano ed escono mentre gli altri continuano. Stato: **Hardware** per la libreria con un gioco alla volta, con entrambi i profili Wine. Due giochi insieme, un client bloccato e un gioco che cade sono in **Simulazione**. `--program` resta il percorso precedente, invariato.

```
Ready ─┬─ ReadyGPUOwner --service SOCKET LOADER BACKEND ─┬─ libreria
       ├─ ReadyGPUOwner --join SOCKET library PROGRAMMA   └─ gioco
       ├─ ReadyGPUOwner --join SOCKET game PROGRAMMA
       └─ ReadyGPUOwner --join SOCKET recorder ReadyRecorder   (solo durante una registrazione)
```

**Ingresso.** `--join` non apre alcun driver. Consegna argomenti, ambiente, directory e descrittori, inoltra TERM, INT e HUP e termina come il programma (128+N per un segnale). Il programma è figlio del servizio, perché solo un figlio eredita la porta delle viste, ma sta nel gruppo di processi di chi lo ha chiesto. Il servizio accetta solo il proprio eseguibile, con lo stesso utente e lo stesso CDHash letto dal kernel, e avvia solo file dentro la stessa app. `READY_JOIN_FDS` aggiunge altri descrittori con lo stesso numero. Non sono ammessi 3 e 4, che portano l'ammissione.

**Nessuno aspetta un altro.** Ogni programma ha un thread che lo avvia, lo ammette a un indirizzo solo suo e lo raccoglie. Un secondo thread esegue le sue richieste, da quando chiede la scheda. Un programma che non la chiede mai, come molti programmi di servizio di Wine, parte e finisce normalmente. La richiesta Mach di una vista viene ricevuta prima di prendere i lock comuni: un client che non la invia fa aspettare solo se stesso.

**Porta per un titolo macOS.** `--join SOCKET title ESEGUIBILE CDHASH` non avvia nulla: Ready avvia il gioco come sempre, con ReadySessionHost, e il servizio lo fa entrare da una porta che vale per una visita. Il servizio apre un socket dal nome casuale nella propria cartella e `--join` scrive `RK_TITLE door=PERCORSO`. Al primo che si presenta la porta si chiude. Prima di dire qualunque cosa il servizio legge dal kernel l'audit token del processo e controlla utente, percorso, validità della firma di ciò che gira e hash della code directory (`SignedAdmission.h`). La firma di un gioco permette spesso di caricarvi altre librerie, quindi chiunque può avere una seconda copia con lo stesso hash: il servizio accetta solo un processo avviato da chi ha chiesto la porta, direttamente o con un solo processo in mezzo (ReadySessionHost). Poi il titolo riceve un numero e il nome di una porta Mach valida per quel solo scambio, e ciascuna parte riconosce l'altra dal trailer del messaggio. Seguono la stessa ammissione e la stessa restituzione dei membri di una famiglia. `RK_TITLE admitted=PID` arriva a Ready, che lo confronta con il numero detto da ReadySessionHost prima di considerare iniziata la sessione; alla fine `RK_TITLE ended=PID`. La porta scade dopo 180 secondi. `Scripts/test_title_door.py` prova tutto questo senza scheda.

**Fine.** Se muore `--join`, il servizio chiude quel programma con TERM e, dopo 8 secondi, con KILL. Se muore il servizio, `--join` termina subito con errore. Quando lo standard input del servizio si chiude, cioè quando Ready si chiude o cade, oppure con un segnale, il servizio non accetta più nessuno, chiude i programmi e rilascia la scheda con la prova completa descritta sotto.

**Budget DMA.** Il budget è uno solo, con lo stesso tetto. Le righe `RK_SERVICE_DMA` dicono quanto è in uso in totale e quanta memoria del Mac ha chiesto ogni programma. I buffer che il driver alloca per sé stanno solo nel totale.

## Modello

Un solo processo possiede OpenPCI, il kernel LKL e il driver della scheda. Ogni client è un processo Darwin distinto con il proprio ICD e parla con un proprio task Linux nell'owner. Le richieste sono tipizzate: nessun ioctl arbitrario. Ogni nome di oggetto viene cercato nella radice RM del client stesso. Nessun indirizzo fisico o di bus e nessun handle RM reale arriva al client.

Il task Linux di ogni client è un utente comune, diverso dagli altri e senza capability. RM gli rifiuta quindi ciò che rifiuta a qualsiasi applicazione. Registrazione e invio non passano dall'owner: il client scrive nei propri canali e suona il doorbell.

## Concedere e revocare una vista

[RangeGrant](../Engine/Backend/SharedLKL/RangeGrant.h) presta un intervallo esatto dell'owner a un figlio verificato con l'audit token completo, versione del PID compresa. La porta è ereditata, senza nome globale. Ogni richiesta porta un nonce monouso.

Darwin non offre una chiamata pubblica che tolga un intervallo a un altro task vivo, come fa `unmap_mapping_range()` su Linux. Servono due tecniche, secondo il tipo di memoria.

| Memoria | Revoca | Garanzia | Limite |
|---|---|---|---|
| RAM ordinaria | `rk_range_replace()`: l'owner mette un oggetto VM nuovo allo stesso indirizzo | Vale anche con client vivo, bloccato o con figli ostili. Gli alias rimasti vedono solo l'oggetto abbandonato | Prima vanno ritirati il DMA e ogni altro alias dell'owner |
| Registri e BAR | Arresto confermato, uscita e raccolta del client, poi il conteggio pubblico dei riferimenti torna alla base | Rileva anche una vista ereditata o ceduta a un terzo processo | Da solo il conteggio prova qualcosa solo se nessuna concessione è attiva sullo stesso oggetto. Con altri client vivi serve anche [l'elenco delle loro viste](#la-prova-con-altri-client-vivi) |

Il conteggio usa `VM_REGION_TOP_INFO`. Nei sorgenti XNU `vm_map_region_walk()`, usata da `mach_vm_region_recurse()`, riporta `SM_EMPTY` e zero riferimenti per gli oggetti fisicamente contigui, quindi per una BAR. `vm_map_region_top_walk()` invece li conta. Il comportamento è stato poi confermato sulla scheda.

### Riserva esportabile

Le pagine di sistema con vista CPU vengono da una parte separata della RAM di LKL, divisa in blocchi da 2 MiB fuori dalla finestra DMA fissa. La patch [export-reserve.patch](../Engine/Kernel/export-reserve.patch) la aggiunge all'allocatore di pagine. Resta spenta senza `lkl_export=` e senza la funzione dell'owner.

- Solo un task Linux con un proprio ambito vi alloca, e solo per i buffer dei driver. Tabelle di pagine e slab restano fuori.
- Un blocco non serve mai due client insieme. Prima di passare a un altro client, l'owner ritira ogni registrazione DMA che lo tocca e gli assegna un oggetto VM nuovo. Se il DMA non è ritirato, il blocco resta escluso.
- L'owner concede una vista scrivibile solo se la pagina viene dalla riserva. Altrimenti rifiuta.
- Un blocco liberato e chiesto di nuovo dallo stesso ambito torna com'era, senza un oggetto nuovo. Ogni ambito è usato una volta sola, quindi un client riavviato non ritrova i blocchi del precedente.

**Pagine del client e pagine del driver.** Il driver NVIDIA chiede con gli stessi flag anche i propri buffer interni. Per questo l'ambito è attivo solo durante le tre richieste tipizzate che creano memoria per il client (`buffer_request()` in [NVObjects.inc](../Engine/Backend/SharedLKL/NVObjects.inc)). Ciò che RM alloca per sé in qualsiasi altro momento, per esempio tabelle di pagine o stato dei canali, viene dalla RAM ordinaria e non condivide mai un blocco con memoria vista dal client. Se l'ambito non si chiude, l'owner non presta più nulla a quel client. Resta scoperto solo ciò che RM allocasse per sé dentro una di quelle tre richieste: nei sorgenti non è stato trovato, ma non è dimostrato.

Il driver NVIDIA conserva proprie riserve di pagine e le riusa tra client. Il banco le spegne con il parametro ufficiale `NVreg_EnableSystemMemoryPools=0`. L'effetto sulle prestazioni non è misurato.

Se i riferimenti di una BAR non tornano alla base, l'owner trattiene la scheda invece di rilasciarla.

## NVIDIA: la pagina USERMODE

Il client si fermava perché il nostro filtro rifiutava `NV_ESC_RM_MAP_MEMORY` per `VOLTA_USERMODE_A`. macOS non aveva respinto nulla. Ora l'owner:

1. accetta solo quell'oggetto, per intero (65.536 byte, scostamento 0), dal client che lo ha creato;
2. esegue la vera richiesta a RM e la vera `mmap` del driver;
3. presta quell'intervallo e trattiene l'indirizzo restituito da RM. Il client riceve un nome casuale con lo stesso allineamento, perché l'ICD usa i bit bassi come scostamento nella pagina.

`RM_USER_SHARED_DATA` è una pagina di RM comune a tutti. Viene concessa in sola lettura, anche se il client chiede la scrittura, e resta allocata finché la GPU è attiva. Le altre mappature passano solo per la memoria di sistema della riserva. VRAM e altre BAR restano rifiutate.

**Isolamento.** Nei sorgenti la pagina espone due registri del tempo e `NOTIFY_CHANNEL_PENDING`. È la stessa pagina fisica per tutti, come su Linux. Un client può notificare il token di un altro canale: secondo i sorgenti la GPU rilegge la coda di quel canale, senza dare accesso ai suoi dati. Resta possibile un disturbo. La sospensione selettiva con `NV2080_CTRL_CMD_FIFO_DISABLE_CHANNELS` non è stata provata sul GSP in uso.

## NVIDIA: VRAM, canali ed eventi

**Viste CPU della VRAM.** RM assegna finestre della BAR1 e le riusa appena la mappatura finisce, mentre un client Darwin potrebbe trattenere la vecchia vista. L'owner duplica quindi la memoria sotto una propria radice RM e mappa il duplicato. Finestra e memoria restano in custodia finché una prova esclude ogni vista rimasta. Con `--program` la prova si fa una volta sola, a client usciti: fino ad allora la VRAM con vista CPU liberata non torna disponibile. In un benchmark completo di Cyberpunk le finestre prestate sono state 37. Il servizio la fa invece finestra per finestra, come segue.

### La prova con altri client vivi

Tutte le finestre sono intervalli dello stesso oggetto VM. Il suo conteggio dice quante viste esistono, non di chi sono. Per i processi dello stesso utente il kernel dice però quali intervalli di un oggetto ha mappato ciascuno (`proc_pidinfo`, API pubblica, senza porta del task). Quindi ([Window.h](../Engine/Backend/SharedLKL/Window.h)):

```
tutti i riferimenti = quelli dell'owner + una costante nel kernel + quelli dei client vivi
```

Se i due lati sono uguali, non resta nulla per la copia di un client caduto, per un discendente, per un diritto in viaggio o per un terzo processo. In quel momento una finestra che nessun client vivo ha mappato non è visibile a nessuno, e nessuno ha più con che cosa rivederla.

- **Arresto.** I client che hanno viste sono fermi con `SIGSTOP` solo per il confronto finale, così nessuno può spostarne una tra i due conteggi. Contano solo gli intervalli ritrovati durante l'arresto: un errore può negare la prova, non concederla. Nello stesso tempo l'owner non presta viste e non tocca le proprie mappature della BAR.
- **Costo.** Gli spazi di indirizzi si leggono prima, con i client in esecuzione: 18 ms per un processo con 60.000 intervalli, misura su sola CPU. L'arresto dura circa 0,8 ms con due-quattro client di prova. Per un gioco con molti thread non è misurato (**Aperto**). Duecento arresti di seguito non hanno interrotto alcuna attesa tra quelle provate (poll, kevent, recv, select, nanosleep, semafori e messaggi Mach, variabili di condizione).
- **Quando.** Subito per le finestre di un client uscito e quando RM non ha più VRAM o finestre. Per un client in esecuzione, quando aspettano 32 finestre o 64 MiB, o da 30 secondi. Mai più di una volta ogni quarto di secondo. Una finestra provata torna a RM alla richiesta successiva del suo client, o entro 90 secondi se il client è fermo.
- **Senza prova.** Dopo la caduta di un gioco macOS ne ha trattenuto la memoria per 37 secondi. Finché quella copia esiste nessuna finestra torna disponibile, nemmeno quelle degli altri, perché non si sa di chi sia il riferimento in più. Gli altri client continuano e ne ricevono di nuove. Al massimo aspetta 1 GiB di VRAM: oltre, una nuova finestra riceve da RM l'errore «risorse insufficienti».

| Memoria | Quando può servire ad altri | Che cosa lo prova |
|---|---|---|
| RAM con vista CPU | Al primo uso da parte di un altro client | Il blocco ha un oggetto VM nuovo e nessuna registrazione DMA |
| Finestre BAR1 e la loro VRAM | Con altri client vivi, una per una | Il conto qui sopra, e nessun client vivo con quell'intervallo |
| VRAM senza vista CPU | Subito, la gestisce RM | Nessun client Darwin l'ha mai vista |
| Pagina USERMODE della BAR0 | Mai: è la stessa per tutti | Non serve una prova. Una vista rimasta può solo suonare un doorbell, come quella di ogni client |
| Pagine di eventi e di stato del monitor | Mai: abbandonate alla fine del client | L'owner non le usa più |
| Tutta la scheda | Dopo l'uscita di ogni client | Conteggi di BAR0 e BAR1 tornati alle rispettive costanti. Senza, l'owner tiene la scheda e scrive `RK_SERVICE retained=1` |

Prima la pagina USERMODE veniva rifiutata a tutti se, senza client, restava un riferimento in più: con un gioco caduto il successivo non sarebbe partito. Ora quel riferimento conta solo al rilascio.

**Ipotesi.** La costante nel kernel resta quella letta prima della prima vista. È stata uguale all'inizio e alla fine in ogni prova fisica, ma solo a client usciti (**Aperto** per sessioni di ore). Una chiamata già nel kernel può finire dopo l'arresto: per questo il confronto si ripete tre volte. La restituzione di una singola finestra usa le stesse richieste RM di un client Linux, in un ordine mai eseguito dall'owner sulla scheda: mappa, `RM_UNMAP_MEMORY`, memoria, file (**Sorgenti**).

**Canali e motori.** Gruppi, canali GPFIFO, motori 3D, calcolo e copia, semafori e mappature GPU sono forme tipizzate. I campi riservati al kernel o a un hypervisor devono essere vuoti.

**Eventi.** Un task Linux dell'owner dorme sui file degli eventi del client e lo sveglia con una pagina condivisa di soli contatori. Non ci sono interrogazioni periodiche.

**Isolamento residuo.** La pagina doorbell resta comune. La sospensione selettiva di un canale altrui e la revoca con client bloccato sulla scheda non sono state provate. Due comandi non documentati (`0x20808159`, `0x20810107`) restano rifiutati e l'ICD prosegue.

## NVIDIA: UVM e CUDA in un client

Stato del 18 dicembre 2026: **Hardware** sulla RTX 2080 Ti per un client nativo e per due client nativi insieme, ognuno col proprio driver. **Simulazione** con la vera `libcuda` 620.85.02 su Turing, Ampere, Ada e Blackwell. Vedi [CUDA su ogni scheda NVIDIA](#cuda-su-ogni-scheda-nvidia).

L'owner carica `nvidia-uvm`. Un client che non apre `/dev/nvidia-uvm` non ne vede traccia. Le forme sono in [NVUvm.h](../Engine/Backend/SharedLKL/NVUvm.h), l'owner in [NVUvm.inc](../Engine/Backend/SharedLKL/NVUvm.inc), il client in [UvmClient.inc](../Engine/Backend/SharedLKL/UvmClient.inc).

### Che cosa chiede libcuda

Le chiamate UVM della colonna «Nei log» sono quelle di un contesto, una copia e un kernel sulla RTX 2080 Ti nel percorso in process (dicembre 2026). Gli argomenti vengono dalla simulazione.

| Chiamata UVM | Nei log | Uso | Nel client |
|---|---|---|---|
| `INITIALIZE`, `MM_INITIALIZE`, `PAGEABLE_MEM_ACCESS` | Sì | Apertura. La seconda risponde `NV_WARN_NOTHING_TO_DO`: questo kernel non ha MMU notifier | Offerta |
| `REGISTER_GPU`, `REGISTER_GPU_VASPACE` e i loro opposti | Sì | Lega la scheda e lo spazio di indirizzi GPU del client al file UVM | Offerta |
| `REGISTER_CHANNEL`, `UNREGISTER_CHANNEL` | Sì | 20 canali nei log e nella simulazione | Offerta |
| `CREATE_EXTERNAL_RANGE`, `MAP_EXTERNAL_ALLOCATION`, `UNMAP_EXTERNAL`, `FREE` | Sì, tranne la terza | Memoria RM del client mappata per la GPU | Offerta |
| `ALLOC_SEMAPHORE_POOL`, `VALIDATE_VA_RANGE` e la `mmap` del file UVM | Sì | Un blocco da 2 MiB | Offerta, con memoria della riserva |
| `MAP_DYNAMIC_PARALLELISM_REGION` | Sì | Una pagina | Offerta |
| Memoria gestita: altra `mmap` del file, `MIGRATE`, `SET_PREFERRED_LOCATION`, `SET_ACCESSED_BY`, `READ_DUPLICATION`, `POPULATE_PAGEABLE`, `DISCARD` | No | `cuMemAllocManaged` | Offerta, nello spazio di indirizzi del client ([Memoria gestita](#memoria-gestita)) |
| Pari, P2P, dma-buf, sparse, strumenti, contatori | No | Più schede, profiler | Rifiutata |

Una chiamata nota e rifiutata riceve `NV_ERR_NOT_SUPPORTED` nel proprio campo di stato. Le chiamate della memoria gestita lo ricevono solo prima del primo intervallo gestito del processo.

**Richieste RM in più.** Classi: `TURING_USERMODE_A` (la stessa pagina di `VOLTA_USERMODE_A`, secondo `usermode_api.c`), `NV50_MEMORY_VIRTUAL`, memoria allocata per classe, descrittori di pagine con la richiesta vecchia, `GT200_DEBUGGER` per la sola maschera degli errori, `NV_CONFIDENTIAL_COMPUTE` per la sola lettura, spazi di indirizzi «esterni» solo dopo l'apertura di UVM. Comandi: letture di capacità, calendario e durata del proprio gruppo di canali, prelazione del proprio gruppo, prenotazione della modalità di calcolo, versione del driver, elenco dei propri canali, limite di clock di CUDA, condivisione con il solo proprio processo.

**Un comando senza nome pubblico.** `cuInit` si ferma senza `0x20808159`. Non compare negli header né nella tabella dei comandi del modulo aperto. Ha la forma di un elenco di indici e valori. L'owner accetta solo i due indici che CUDA chiede (`0x0c`, `0x25`), senza altri dati in ingresso. Dal 21 dicembre 2026 non serve più aver aperto UVM: il driver Vulkan chiede le stesse due voci e non lo apre. Il significato è **Aperto**. Anche gli altri senza nome (`0x20808162`, `0x20810108`) sono ora inoltrati: vedi [Comandi che RM non conosce](#cuda-su-ogni-scheda-nvidia).

**Dimensioni delle BAR.** Su una scheda PCI Express `cuInit` chiede `BUS_GET_PCI_BAR_INFO` e, se viene rifiutato, risponde 100, «nessuna scheda». L'owner lo ammette come lettura senza dati in ingresso. Restituisce numero e dimensioni e azzera la posizione di ogni BAR prima della pagina comune. CUDA non ne ha bisogno (**Simulazione**).

**Memoria registrata per indirizzo.** Con la scheda che dichiara DMA coerente, come quella vera, CUDA registra i propri buffer di comandi (`NV01_MEMORY_SYSTEM_OS_DESCRIPTOR`, 2 e 4 MiB) e chiede che la GPU li tenga in cache. Il client li sostituisce con memoria della riserva, come per Vulkan, sempre senza cache della GPU: RM non offre una vista CPU diretta dell'altra.

### File e chiamate di sistema dei driver

Stato del 21 dicembre 2026, ramo `claude/hw-video`: **Simulazione** (solo CPU, schede simulate). Sulla scheda nulla di questo paragrafo è ancora stato ripetuto.

I driver Linux di un client (ICD Vulkan, `libcuda`, `libnvcuvid`, `libnvidia-encode`) chiedono file e chiamate di sistema come su Linux. Ogni richiesta ha una di quattro risposte:

1. **macOS**, attraverso il loader ELF: memoria, thread, tempo, e i file del processo stesso (`/proc/self/maps`, `/proc/cpuinfo`, `/proc/stat`).
2. **Una directory privata sul Mac**: la home Linux e le cache.
3. **Il kernel dell'owner**, per un insieme chiuso di nomi ([Control.h](../Engine/Backend/SharedLKL/Control.h)): li apre il task Linux del client, utente comune, in sola lettura. Non passa mai un percorso: passa il numero del nome.
4. **Il client stesso**, con l'errore che Linux dà a un utente comune ([FilesClient.inc](../Engine/Backend/SharedLKL/FilesClient.inc)).

La regola: la risposta di un Linux con questa scheda e i moduli caricati. Resta rifiutato solo ciò che unirebbe due client o che in questo disegno non esiste, e allora l'errore è quello che Linux darebbe in quella situazione, mai `ENOSYS` per una chiamata che i driver fanno e che Linux ha. In simulazione non resta alcun `RK_MISSING`.

L'inventario viene dai log della RTX 2080 Ti (`gate-enc2`: un client con CUDA, NVENC e NVDEC, un client con Vulkan Video) e dalle simulazioni con ogni chiamata non servita in elenco (`READY_ELF_UNSERVED=1`). «Volte» è il conteggio nei due client della scheda, nell'ordine. Una riga `RK_MISSING` compare solo alla prima chiamata con quel numero: per quelle il conteggio viene dalla simulazione, per client.

**File del kernel dell'owner.**

| Richiesta | Volte | Linux | Prima | Ora | Perché |
|---|---|---|---|---|---|
| `access /sys/module/nvidia/initstate` | 8, 2 | c'è | owner | invariato | — |
| `access /sys/module/nvidia_uvm/initstate` | 1, 0 | c'è, modulo caricato | `ENOENT` dal client: nome fuori dall'insieme | owner: c'è se ha caricato `nvidia-uvm` | Il fatto lo conosce il suo kernel. Con `ENOENT` il driver cercava `modprobe` e `nvidia-modprobe` |
| `access /sys/module/nvidia_modeset/initstate` | 0, 1 | c'è | owner (`ENOENT`: nelle prove il modulo non è caricato) | invariato, ora anche leggibile | — |
| `open /proc/meminfo` | 0, 2 | c'è | `ENOENT` | owner | Il driver Vulkan legge `MemTotal`, `MemFree`, `MemAvailable`, `Buffers`, `Cached`. La memoria di sistema che chiede a RM è del kernel dell'owner: i numeri sono i suoi, come nel percorso in process. Sono totali, non dati di un altro client: su Linux ogni processo li legge |
| `fopen /proc/devices` | 1, 0 | c'è | `ENOENT` | owner | Il driver vi cerca il numero di `nvidia-uvm` |
| `fopen /proc/sys/kernel/modprobe` | 1, 1 | `/sbin/modprobe` | `ENOENT` | owner | Letto solo quando un modulo manca |
| `open /sys/devices/system/memory/block_size_bytes` | 8, 2 | c'è nei kernel con memoria a blocchi | owner: `ENOENT` | invariato | LKL non ha `CONFIG_MEMORY_HOTPLUG`: anche Linux, senza, non ha il file. Il driver ne manderebbe il valore con `NV_ESC_SYS_PARAMS` (ioctl 214): sulla scheda non parte mai |
| `unlink` e `symlink` di `/dev/char/195:255` e `/dev/char/195:0`, prima di ogni apertura | 8 e 21, 2 e 7 | con udev il collegamento c'è: `EACCES`, `EEXIST` | `ENOSYS` (`RK_MISSING` 35 e 36); poi `stat` di `195:0` dava `ENOENT` | il client chiede all'owner se il nome c'è: `EACCES` e `EEXIST` se c'è, `ENOENT` e `EACCES` se manca | Le directory sono di root, il task del client no. L'owner crea entrambi i collegamenti. Con `stat` riuscito il driver non cerca più `nvidia-modprobe` |
| `unlink`, `symlink` e `stat` di `/dev/char/<major>:0` di `nvidia-uvm`; `mknod` di `/dev/nvidia-uvm-tools` | 1 ciascuno per client in simulazione, da quando `/proc/devices` si legge | con udev i collegamenti e i nodi ci sono | — | il major viene da `/proc/devices` dell'owner; il collegamento c'è quando c'è il nodo (`EACCES`, `EEXIST`, `stat` del nodo). `/dev/nvidia-uvm-tools` è un nome dell'insieme: si vede, non si apre (`EACCES`) | Il major di `nvidia-uvm` lo sceglie il kernel, quindi il nome non può stare nell'elenco fisso. Lo strumento guarda nello stato UVM degli altri processi: isolamento |
| `stat /usr/bin/nvidia-modprobe`, `stat /sbin/modprobe` | 23 e 1, 8 e 1 | ci sono | `ENOENT` | `ENOENT` | Qui non esistono programmi Linux: i moduli li carica l'owner. Il driver li cerca solo se manca un modulo o un collegamento, e prosegue senza |
| `stat` e `opendir` di `/sys/bus/pci/devices` | 1, 1 | c'è, con una voce per dispositivo | `ENOENT` | la directory c'è ed è vuota; `/sys/bus/pci/rescan` e `…/<indirizzo>/rescan` rispondono `EACCES` | Il driver la legge solo quando un modulo manca, prima di chiedere una nuova scansione del bus, che spetta a root. Le voci dei dispositivi restano fuori: portano indirizzo di bus e posizione delle BAR, che a un client non arrivano. Il driver non vi legge altro (nessuna richiesta di `vendor`, `device` o `class` nei log) |
| `stat /proc/driver/nvidia/gpus/…/numa_status` | 8, 2 | `ENOENT`: RM crea il file solo con NUMA attivo (`nv-procfs.c`) | `ENOENT` | `ENOENT` | Come Linux |
| `open /dev/nvidia-modeset` | 0, 1 | si apre | `EACCES` | `EACCES` se il nodo c'è, `ENOENT` se `nvidia-modeset` non è caricato | Le uscite sono dell'owner ([Il monitor della scheda](#il-monitor-della-scheda)): NVKMS darebbe a un client modi e schermo di tutti. Sulla scheda, con il rifiuto, il driver è andato avanti |
| `open /dev/mods` | 0, 4 | `ENOENT`: è il driver di diagnosi di NVIDIA | `EACCES` | `ENOENT` | L'owner non ha il nodo: il client lo chiede prima di rispondere «negato» |

**Home e cache.** Prima la home era `/root`, che in un client non esiste: `mkdir /root` e `mkdir /root/.nv/ComputeCache` ricevevano `ENOSYS`, l'apertura di `.metadata` `ENOENT`, e CUDA restava senza cache; lo stesso per `/root/.cache/nvidia/` del driver Vulkan. Ora la home è una directory del Mac, privata (0700), con dentro `.cache` e `tmp` ([elf_host_files.inc](../Engine/Backend/src/elf_host_files.inc)). `READY_ELF_HOME` la nomina. Senza, un client prende nell'ordine: `home` dentro `READY_ELF_CACHE_HOME` (la cartella che Ready dà a ogni gioco), `Library/Caches/Ready/LinuxHome` dell'utente, la stessa nella cartella di cache per utente di macOS. `HOME`, `TMPDIR` e la home dell'account (`getpwuid`) dicono la stessa cosa. Le directory del Mac sopra la home esistono anche per i driver (`mkdir` risponde `EEXIST`): `libcuda` crea il percorso un pezzo alla volta, dal primo. I file di profilo (`~/.nv/nvidia-application-profiles-rc`, `~/.nvidia-aftermath-rc`) e `~/.nv/GLCache` si cercano lì e mancano, come in una home nuova. Il processo che tiene il kernel (percorso in process) resta su `/root` nel filesystem di LKL, salvo `READY_ELF_HOME`. In simulazione `libcuda` crea `.nv/ComputeCache/.metadata`.

**Chiamate.**

| Richiesta | Volte | Linux | Prima | Ora | Perché |
|---|---|---|---|---|---|
| `mkdirat /dev/shm`, `mount` tmpfs | 1 e 1 in simulazione | — | `RK_MISSING` 34 e 40 | non partono più | Non erano di `libcuda` ma del loader, per dare `shm_open` sopra LKL |
| `shm_open` | 1 in simulazione | un file in `/dev/shm`, comune ai processi dell'utente | `ENOENT` dopo le due chiamate sopra | memoria del solo processo ([elf_client_files.inc](../Engine/Backend/src/elf_client_files.inc)): creare, riaprire per nome, `O_EXCL`, `shm_unlink`; un nome che il processo non ha creato risponde `ENOENT` | Un client non condivide nulla con un altro processo: il segmento è un file del Mac senza nome, tenuto dal descrittore. `libcuda` chiede solo `cuda_injection_path_shm` (una libreria da iniettare, per il debug), che nessuno ha creato: `ENOENT`, come su Linux |
| `mkdirat /root`, `mkdirat /tmp` | 1 e 1 in simulazione | — | `RK_MISSING` 34 | non partono più | Erano del loader, per la home in LKL |
| Creare, togliere, rinominare, cambiare permessi o montare fuori dalle directory private | — | `EEXIST`, `EACCES`, `EPERM`, `ENOENT` | `ENOSYS` | l'errore di un utente comune: il nome c'è già (`EEXIST`), la directory è di root (`EACCES`), manca la directory (`ENOENT`), `mount` e `umount2` (`EPERM`) | Un client non cambia nulla dell'owner. La riga `RK_LINUX_USER` dice numero, nome ed errore |
| `timerfd_create(CLOCK_MONOTONIC)` | 2 in simulazione | riesce | `RK_MISSING` 85 | un timer del processo ([WaitClient.inc](../Engine/Backend/SharedLKL/WaitClient.inc)): `timerfd_settime`, `timerfd_gettime`, `read`, `ppoll` | `libcuda` lo crea insieme a un socket per collegarsi al profiler di NVIDIA (`/run/nvidia/nsight-perf/router.*`): nel suo codice `timerfd_create`, `socket` e `connect` sono di seguito |
| `socket(AF_UNIX, SOCK_SEQPACKET)` | 3 in simulazione, 5 ora che il timer riesce | riesce | `RK_MISSING` 198 | un socket del processo ([WaitClient.inc](../Engine/Backend/SharedLKL/WaitClient.inc)) | Nessun altro processo può nominarlo o raggiungerlo, e lui non raggiunge nessuno. Che cosa ne fa `libcuda`, dal suo codice, nelle tre righe seguenti. Nessuna libreria nei log chiede altre famiglie: `AF_INET` e le altre rispondono `EAFNOSUPPORT` |
| `unlink("")`, `bind` al nome astratto `cuda-uvmfd-<spazio>-<pid>`, `listen(128)`; poi `poll` insieme agli altri file, `close` alla fine | 1 per client | riescono (`unlink` del nome vuoto: `ENOENT`, che `libcuda` accetta) | — | riescono; `accept` non ha mai nessuno (`EAGAIN`, oppure aspetta fino a `shutdown`, che dà `EINVAL`, o a `close`); `poll` non lo segnala mai | È l'ascolto per i processi che vorrebbero importare la sua memoria. In un client nessun altro processo può collegarsi |
| `connect` a un nome su cui il processo stesso ascolta | nessuna nei log | la connessione riesce | — | riesce, dentro il processo: `accept` dà l'estremo del server; i due estremi portano dati con i confini del tipo (un record troppo lungo per il buffer è tagliato con `MSG_TRUNC`, un flusso si legge a pezzi qualsiasi); `SCM_RIGHTS` consegna un secondo numero per lo stesso file, come `dup` (file dell'owner con la via di `dup` esistente, file del Mac, oggetti del processo); `SO_PASSCRED` e `SO_PEERCRED` dicono questo processo; `shutdown` e `close` danno fine del file, `EPIPE` e `POLLHUP`; i descrittori di un messaggio mai letto si chiudono con la connessione | È ciò che Linux fa per un processo solo. `libcuda` non la usa: `cuIpcOpenMemHandle` su un handle esportato dallo stesso processo risponde 201 (`CUDA_ERROR_INVALID_CONTEXT`) senza toccare il socket (**Simulazione**). |
| scrivere (`write`, `writev`, `send`, `sendmsg`) su un socket o una pipe che nessuno legge più | nessuna nei log | `EPIPE` e `SIGPIPE` al thread che scrive, salvo `MSG_NOSIGNAL` | — | `EPIPE` e `SIGPIPE` dal loader (`linux_broken_pipe`): bloccato, solo `EPIPE`; ignorato da una libreria, solo `EPIPE`; con un gestore installato da una libreria, il gestore gira sul thread con il `siginfo` di Linux (`SI_USER`, questo processo); con l'azione predefinita il processo termina. Finché nessuna libreria ha impostato un'azione vale quella del programma macOS, perché su Linux le librerie stanno nel programma e ne condividono le azioni: il segnale del Mac va al thread (`ELF_SIGPIPE action=…`) | L'unico `sendmsg` di `libcuda` non passa `MSG_NOSIGNAL`. Nessuna libreria nei log installa un gestore per `SIGPIPE` (nessuna riga `ELF_SIGACTION`). Un segnale bloccato non resta in attesa come su Linux; la terminazione per azione predefinita non è nella sonda, che ne morirebbe |
| `setsockopt(SO_PASSCRED)`, `connect` a `/run/nvidia-mps/control` e `/tmp/nvidia-mps/control` | 1 e 1 per client | `ENOENT` senza il servizio MPS | — | `ENOENT` | Il servizio MPS non c'è |
| `connect` a `/run/nvidia/nsight-perf/router.provider/.sock` e `…/user.0/router.provider/.sock`, con il timer sopra | 1 e 1 per contesto | `ENOENT` senza il profiler | — | `ENOENT` | Il profiler di NVIDIA non c'è |
| `mmap` di 8 byte di `.nv/ComputeCache/.metadata`, condivisa e scrivibile | 1 per client (sulla scheda: `RK_NV_VIEW_REFUSED bytes=8`) | riesce | `EACCES`: in un client ogni mappa di file era trattata come pagina di dispositivo | macOS mappa il file della directory privata (`ELF_MMAP_FILE`); senza `MAP_SHARED` o `MAP_PRIVATE`, o con lunghezza zero, `EINVAL`; scrivibile e condivisa su un file aperto in lettura, `EACCES` | È l'indice della cache di `libcuda`. Le mappe dei file dell'owner non cambiano: i dispositivi seguono le regole di RM; i file di testo di `/proc` e `/sys`, che nessun driver mappa, rispondono `EACCES` dove Linux direbbe `ENODEV` |
| `lseek(2, 0, SEEK_CUR)` all'avvio | 1, 1 | posizione o `ESPIPE` | `EBADF` | la risposta del Mac per il suo standard error | Lo standard error è quello del Mac, come per `write` |
| `realpath("/proc/self/exe")`, `open /proc/self/exe` | 1 in simulazione | l'eseguibile | `ENOENT` | l'eseguibile del Mac; in sola lettura | `libcuda` vuole sapere in quale programma è; `readlink` rispondeva già |
| `fopen /proc/self/status` | 1, 0 | il file del processo | `ENOENT` | dal Mac: `Name`, `State`, `Tgid`, `Pid`, `PPid`, `Uid` e `Gid` (quelli che `getuid` dà ai driver), `VmSize`, `VmHWM`, `VmRSS` (`task_info`), `Threads` (thread del processo), `Cpus_allowed` (tutti i processori), i cambi di contesto (`getrusage`) | Il task Linux nell'owner non è questo processo. Manca `Mems_allowed`, che `libcuda` vi cerca: macOS non ha nodi di memoria, come un Linux compilato senza |
| `fopen /proc/sys/vm/mmap_min_addr` | 2, 0 | 65536 | `ENOENT` | la fine della pagina zero del programma (4 GiB per un programma macOS a 64 bit) | È il primo indirizzo che il processo può mappare, e qui lo decide macOS |
| `fopen("/proc/self/task/<tid>/comm", "wb")` | 4, 0 | dà il nome al thread | `ENOENT` | il nome arriva a macOS (`pthread_setname_np`) | `libcuda` nomina i thread che avvia (`cuda-EvtHandlr`) dal thread che li ha creati. macOS lascia che un thread nomini solo se stesso: il nome aspetta e il thread lo prende alla sua prossima attesa (`poll`, condizione, semaforo); il file lo rilegge subito. Un numero che non è un thread del processo: `ENOENT` |
| `fopen` di `/sys/devices/system/cpu/cpu<N>/topology/physical_package_id`, `core_cpus`, `cache/index<K>/level` | 0; 1, 0, 1 | ci sono | `ENOENT` | dal Mac: un solo pacchetto, un thread per core, livelli di cache 1, 1 e 2 (`hw.l1dcachesize`, `hw.l1icachesize`, `hw.l2cachesize`) e il loro tipo; anche `possible`, `present`, `online` | Le dimensioni delle cache restano fuori: cambiano tra i due tipi di core e macOS non dice quale core è di quale tipo |
| `sysinfo` | — | i numeri del sistema | memoria del Mac, libera dichiarata a metà | memoria totale (`hw.memsize`), libera (pagine libere di `host_statistics64`), swap (`vm.swapusage`), carico (`getloadavg`), tempo dall'avvio, thread del processo; buffer e memoria condivisa 0 | La memoria da cui il processo alloca è del Mac. `/proc/meminfo` viene invece dall'owner, perché descrive la memoria che il driver chiede a RM |
| `stat /proc/<pid>/ns/pid` | 2, 0 | il numero dello spazio dei processi | `ENOENT`: il loader provava a creare un file nell'owner | un numero proprio di questo processo (`0xf0000000` più il pid), device 0:4 come `nsfs` | Il task Linux del client condivide gli spazi con quelli degli altri client, ma questo processo non ne raggiunge nessuno: è solo nel suo. `libcuda` confronta il numero con quello di un altro processo prima di condividere memoria |

**Librerie cercate con `dlopen`.**

| Nome | Volte | Su Linux | Ready |
|---|---|---|---|
| `libnvrm_host1x.so`, `libnvrm_gpu.so`, `libnvrm_sync.so`, `libnvtegrahv.so` | 0; 2, 1, 1, 1 | non ci sono: sono di Tegra, il pacchetto 620.85.02 non le ha | non ci sono |
| `libnvcucompat.so` | 1, 0 | non c'è nel pacchetto | non c'è |
| `libnvcuextend.so.620.85.02` | 1, 0 | c'è (146 KiB, `cuExtendInit` e altre sei funzioni; oltre alla libc dipende solo da `libcuda`) | il loader la carica se il profilo la contiene; il profilo di oggi non la contiene. In simulazione, con il file accanto: nessuno stub, `libcuda` trova `cuExtendInit`, la prova CUDA passa con le stesse richieste a RM |
| `libdbus-1.so.3`, `libdrm.so.2` | 0; 1, 2 | librerie del sistema, di solito presenti | non ci sono: qui non c'è un bus D-Bus; `libdrm` entra solo se il profilo la contiene |

**I profili delle applicazioni.** `/usr/share/nvidia/nvidia-application-profiles-620.85.02-rc` (1, 3; 21.675 byte) e `-key-documentation` fanno parte del pacchetto del driver e su Linux ci sono. Il loader li serve in sola lettura da `share/nvidia/` accanto alla cartella `lib/` del profilo, in ogni processo, se il profilo li contiene (il profilo di oggi non li contiene). Li leggono le librerie che hanno le chiavi: `libnvidia-eglcore` contiene 27 dei nomi di chiave documentati o usati dal file, `libnvidia-glsi` e `libcuda` uno ciascuna, le librerie dei codec nessuno. Il file ha 33 profili e 150 regole per nome di processo, riga di comando o libreria caricata. Quelle che toccano un gioco Windows sotto Wine: `PinToPCores` (13 nomi, tra cui `DOOMEternalx64vk.exe`, `r5apex.exe`, `GTA5.exe`), `PromoteSysmemToHostVisibleVidmem` (37 nomi, tra cui `F1_22.exe`, `crysis3.exe`, `sc2.exe`: la memoria di sistema senza cache diventa VRAM visibile alla CPU), `IdleQueueOnSwapchainOOD` (9), `HostVisibleVidmem` spento per `DawnOfWar3`, `GLLogMaxAniso` per `RocketLeague` (solo OpenGL). Per CUDA: `0x166c5e` per `obs` e `Discord`. In simulazione, con i due file accanto, `libcuda` e la sonda li aprono e le prove passano. Cyberpunk 2077 non ha regole.

**Che cosa resta `ENOENT` e perché.**

- `/usr/bin/nvidia-modprobe`, `/sbin/modprobe`: in questo disegno non ci sono programmi Linux (righe sopra).
- `/proc/driver/nvidia/gpus/…/numa_status`, `/sys/kernel/realtime` (1, 0: solo nei kernel `PREEMPT_RT`), `/etc/nvidia/nvidia-application-profiles-rc` e `.d` (li scrive l'amministratore): mancano anche su un Linux con questa scheda.
- `/etc/egl/egl_external_platform.d` e `/usr/share/egl/egl_external_platform.d` (0; 1 e 1): piattaforme EGL di Wayland e X11, che qui non ci sono.
- Le voci di `/sys/bus/pci/devices`: isolamento, sopra.
- Le ioctl 53 (`NV_ESC_RM_SHARE`) e 214 (`NV_ESC_SYS_PARAMS`) sono richieste a RM, non file: dal 22 dicembre 2026 vanno entrambe a RM e al driver (vedi [Rifiuti che restano](#cuda-su-ogni-scheda-nvidia), «Politiche di condivisione» e «La misura dei blocchi di memoria»). La 214 non parte né sulla scheda né in simulazione: nessuno dei due kernel ha `block_size_bytes`.
- Una chiamata di sistema che nessun driver ha fatto finora (per esempio `socketpair`, `epoll`) riceve ancora `ENOSYS` e una riga `RK_MISSING`: così la prima che compare si vede.

**Prove (21 dicembre 2026, solo CPU).** [linux_view_probe.c](../Engine/Backend/tests/linux_view_probe.c), collegato con i sorgenti del client e avviato dall'owner simulato come `cuda_probe.c`, chiama i punti d'ingresso che i driver importano e le chiamate di sistema dietro di essi, con i nomi e i numeri di questo paragrafo: 182 risposte su 182 come scritto (`LINUX_VIEW done failures=0`), nessun `RK_MISSING`. Comprende un thread fermo in `accept` che torna con `EINVAL` allo `shutdown` del socket, una connessione del processo al proprio ascolto con dati, descrittori passati e chiusura, e l'apertura con `libcuda` di un handle IPC esportato dallo stesso processo (201). Il gate lo esegue (`ok files and system calls of the drivers in a client`). [elf_host_files_test.c](../Engine/Backend/tests/elf_host_files_test.c) prova la scelta della home. Le prove CUDA su tu102 (con i due client uccisi al lavoro) e quelle NVENC/NVDEC simulate danno le stesse righe di prima; CUDA su ga102 e ad102 passa. Nel kernel simulato mancano `/proc`, `nvidia_uvm/initstate` e `/dev/char/195:0`: lì l'owner risponde `ENOENT` e il driver cerca ancora `nvidia-modprobe`. Sulla scheda devono sparire tutti i `RK_MISSING`, gli `errno=38` e la ricerca di `nvidia-modprobe`; `/proc/meminfo` deve aprirsi; devono comparire `RK_SOCKET call=bind abstract=1 name=cuda-uvmfd-… status=0` e i quattro `connect … status=-2`.

### Perché un client resta isolato

- **Uno spazio per file.** Lo spazio UVM appartiene al file aperto dal task Linux del client. I task dei client condividono un solo `mm`, e lì l'owner non mappa mai `/dev/nvidia-uvm`. Gli intervalli gestiti stanno nel client mm di quel solo client, con pagine della sua sola riserva ([Memoria gestita](#memoria-gestita)).
- **Nomi.** File, radice, oggetto e canale si cercano nelle tabelle del client stesso. Nessun handle RM, descrittore o indirizzo dell'owner viene accettato. In più, quando UVM duplica un oggetto, RM ne confronta il proprietario con il task che ha chiamato: ogni client ha il proprio utente e il proprio processo (**Sorgenti**, `cliresShareCallback`).
- **Che cosa vede la GPU.** Solo memoria RM dello stesso client, nei limiti controllati da UVM. Registri, doorbell e la pagina comune di RM non si possono mappare.
- **Pool di semafori.** UVM prende le pagine dei propri pool con gli stessi flag delle tabelle di pagine. La riserva non può distinguerle, quindi quelle pagine non vengono mai prestate. Allo stesso indirizzo l'owner crea un intervallo esterno con memoria RM del client presa dalla riserva. La riserva è aperta solo per quell'allocazione, mai durante una chiamata UVM.
- **Memoria della CPU.** CUDA riserva un intervallo e poi vi colloca le viste con indirizzo fisso. Il client lo permette solo dentro intervalli che le stesse librerie hanno ottenuto.
- **Budget.** Tutto passa dal budget DMA esistente. Il contesto della simulazione chiede circa 79 MiB di memoria di sistema, 68 dei quali registrati per indirizzo, e 153 MiB di VRAM, oltre a ciò che UVM alloca per sé alla prima registrazione della scheda (non misurato nel client).

**Fine normale o improvvisa.** L'owner chiude i file UVM prima di quelli di RM. Secondo i sorgenti `uvm_va_space_destroy` ferma i canali, li stacca, toglie le mappature e restituisce i riferimenti. Poi RM libera la radice. Le viste della VRAM restano in custodia come per Vulkan.

**Limiti.**

- Un client può tenere occupato il lock `mmap` comune mentre registra la scheda: un altro client aspetta.
- Un fault della GPU in uno spazio CUDA annulla i canali di quel client. Non è stato provato.
- Classi ammesse: quelle di Turing, Ampere, Ada e Blackwell elencate in [CUDA su ogni scheda NVIDIA](#cuda-su-ogni-scheda-nvidia).
- La cache di CUDA sta in `CUDA_CACHE_PATH`, che Ready imposta nelle proprie sessioni, oppure in `.nv/ComputeCache` nella home Linux del client.

### Prove

[nv_uvm_test.c](../Engine/Backend/tests/nv_uvm_test.c) fa parte della prova solo CPU qui sotto. Prima manda a `Control.c` richieste malformate, sconosciute, con nomi altrui e con handle RM reali. Poi avvia la vera `libcuda` in processi isolati, con il vero protocollo e la vera libreria del client. RM, UVM e GPU sono finti ([nv_uvm_sim.h](../Engine/Backend/tests/nv_uvm_sim.h)): la GPU finta copia memoria e scrive semafori solo dove UVM ha mappato, e non esegue kernel. Le risposte del finto RM su bus, classi, motori di copia, ECC e unità di calcolo seguono i sorgenti per una TU102. Con quelle, da `cuInit` alla creazione del contesto l'ordine di controlli, allocazioni e registrazioni coincide con il log in process. Fanno eccezione due controlli che lì seguono richieste qui rifiutate.

| Simulazione, 17 dicembre 2026 | Risultato |
|---|---|
| `cuInit`, contesto, 20 canali, copia di 4 MiB andata e ritorno | Riuscita, nessun byte diverso |
| Stream con callback, compilazione PTX, invio di un kernel | Riusciti, il kernel non viene eseguito |
| `cuMemAllocManaged` | Errore, come previsto allora; ora riesce ([Memoria gestita](#memoria-gestita)) |
| `cuDeviceTotalMem`, `cuMemGetInfo` | Riusciti |
| Posizione delle BAR arrivata a un client | Mai |
| Due client insieme, uno ucciso dopo la creazione del contesto o dopo l'invio | L'altro finisce, nessun oggetto rimasto |
| Nomi altrui arrivati a RM o UVM, allocazioni di UVM nella riserva | 0 e 0 |

Sulla scheda: `test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --query … --dma-results … --cuda`. Avvia [cuda_probe.c](../Engine/Backend/tests/cuda_probe.c) come unico client e scrive `cuda.json` con ogni passo e ogni chiamata rifiutata. L'esito atteso è `CUDA_PROBE done=0`, con `copy … wrong=0` e `kernel … wrong=0`. Tra le richieste a RM non è atteso nessun rifiuto: la politica di condivisione di `cuIpcGetMemHandle` va a RM (`RK_NV_SHARE type=1 … status=0`, atteso `rm_status=0` e `CUDA_PROBE ipc result=0`). Dal 21 dicembre 2026 nessun `RK_RM_QUERY … admitted=0` è atteso: 314, 15630, 545271810 e 545325320 sono inoltrati a RM o al firmware. Ogni altro è una richiesta che la simulazione non ha mostrato.

Due rifiuti avrebbero un significato preciso. `15618` (`0x3d02`) vorrebbe dire che RM chiede di svuotare a mano la cache della CPU: CUDA ignora l'errore e i dati potrebbero essere vecchi. Nel percorso in process non compare. `545259925` (`0x20800195`) compare solo se la scheda dichiara funzioni da calcolo che la 2080 Ti, secondo il log in process, non dichiara.

## CUDA su ogni scheda NVIDIA

Ogni processo apre il proprio driver anche per CUDA: `libcuda` gira accanto all'ICD nel client e le sue chiamate al kernel passano dalle stesse richieste tipizzate. Prove del 18 dicembre 2026 sul ramo `codex/per-process-cuda`.

### Classi per generazione

Il driver fissato elenca per ogni chip le proprie classi (`src/nvidia/generated/g_gpu_class_list.c`). L'owner ammette, con gli stessi record e le stesse regole di Turing:

| Tipo | Turing (TU10x) | Ampere (GA10x) | Ada (AD10x) | Blackwell (GB20x) |
|---|---|---|---|---|
| Canale GPFIFO | `C46F` | `C56F` | `C56F` | `C96F`, `CA6F` (e `C86F`) |
| Copia | `C5B5` | `C7B5` | `C7B5` | `CAB5` |
| 3D e calcolo | `C597`, `C5C0` | `C797`, `C7C0` | `C997`, `C9C0` | `CE97`, `CEC0` |
| Pagina dei registri | `C361`, `C461` | `C561` | `C561` | `C661`, `C761` solo BAR0 |

Per le proprie regole l'owner dà un solo nome a ogni tipo: ogni canale vale come `TURING_CHANNEL_GPFIFO_A` e ogni pagina dei registri come `VOLTA_USERMODE_A`. RM riceve sempre la classe chiesta dal client. Da Hopper in poi la pagina dei registri ha un record (`NV_HOPPER_USERMODE_A_PARAMS`): l'owner accetta solo la pagina della BAR0 senza privilegi, la stessa delle classi precedenti (`usermode_api.c`). La pagina dei campanelli nella BAR1 (`bBar1Mapping=1`) e quella privilegiata restano rifiutate.

### Richieste in più di libcuda

Tutte segnate `NON_PRIVILEGED` da RM stesso nella tabella dei comandi: un processo Linux qualsiasi può chiederle.

| Comando | Che cosa | Nel client |
|---|---|---|
| `NV0000 SYSTEM_GET_FEATURES`, `OS_UNIX_MEMACCT_GET_IMPL` | Funzioni del driver, tipo di contabilità della memoria | Lettura, l'owner manda zeri |
| `NV2080 GPU_GET_SKYLINE_INFO`, `GET_GPU_FABRIC_PROBE_INFO`, `BUS_GET_C2C_INFO` | Partizioni possibili, NVLink fabric, collegamento C2C | Lettura, solo uscita |
| `NV2080 GR_GET_SM_ISSUE_RATE_MODIFIER` | Velocità delle unità di calcolo (Blackwell) | Lettura, solo la rotta GR predefinita |
| `NV2080 MC_SERVICE_INTERRUPTS` | Fa gestire a RM ciò che è in attesa per il motore grafico (Ampere e successive) | Ordine, solo `GRAPHICS` o `ALL`, nessun dato |

**Comandi che RM non conosce.** Che cosa fa RM 620.85.02 con un controllo che arriva da un programma (**Sorgenti**: `_nv04ControlWithSecInfo` in `rmapi/entry_points.c`, `RmDeprecatedGetControlHandler`):

1. Otto forme vecchie diventano i loro comandi V2 (`rmDeprecatedControlTable`).
2. Un comando con il bit 15, cioè delle categorie `LEGACY` da 0x80 a 0xff di `ctrlxxxx.h` (`IsGssLegacyCall`), non passa dalle tabelle del modulo kernel. `RmGssLegacyRpcCmd` (`rmapi_gss_legacy_control.c`) copia il record così com'è, lo manda al firmware GSP con il nome del client e dell'oggetto e ricopia la risposta se lo stato è `NV_OK`. Chiede solo che l'oggetto abbia una GPU e, per le categorie da 0xc0, che il chiamante sia root. Lo stesso fa `binapiControl_IMPL` (`binary_api.c`) con ogni comando mandato a un oggetto `NV2081_BINAPI`. La copia è piatta: un indirizzo nel record non viene mai seguito. Il firmware ha tabelle proprie, più ampie di quelle del modulo, con misura e flag di ogni comando (in `gsp_tu10x.bin` e `gsp_ga10x.bin` si leggono senza decifrare nulla). Che cosa risponde a un comando che non ha non risulta dai sorgenti.
3. Per ogni altro comando `_rmapiRmControl` (`rmapi/control.c`) confronta prima la misura del record con quella della tabella e, se è diversa, risponde `NV_ERR_INVALID_ARGUMENT` senza fare altro. Poi l'oggetto cerca il comando nella tabella della propria classe (`resControlLookup` in `rs_resource.c`) e, se manca, risponde `NV_ERR_NOT_SUPPORTED`. Per una radice, un device e un subdevice non succede altro.

«Non supportato» è quindi la risposta di RM solo nel terzo caso. Fino al 21 dicembre 2026 il client la dava da sé anche per i comandi del firmware, e sulla RTX 2080 Ti il firmware ha poi risposto `NV_OK` a quattro di quelli (`0x20808159` e i tre delle sessioni di codifica): una risposta inventata. Ora:

- **Terzo caso.** Il client manda il solo numero del comando e l'owner risponde `NV_ERR_NOT_SUPPORTED` senza chiamare RM, se l'oggetto è la radice, un device o un subdevice di quel client; per ogni altro oggetto rifiuta (`RK_RM_UNKNOWN` nel log). L'elenco dei comandi che il modulo conosce è [NVExports.h](../Engine/Backend/SharedLKL/NVExports.h), generato dal driver fissato con [rm_exports.py](../Engine/NVIDIA/tools/rm_exports.py) e confrontato con l'archivio a ogni preparazione; `rk_rm_unknown()` non vale mai per un comando con il bit 15.
- **Misura sbagliata.** Per `GPU_ATTACH_IDS` e `GPU_DETACH_IDS` con un record di un'altra misura su una propria radice il client risponde `NV_ERR_INVALID_ARGUMENT` (`RK_RM_WRONG_SIZE`). Prima rispondeva `NV_ERR_INVALID_PARAM_STRUCT`, che è la risposta di `resControlLookup` e arriverebbe solo dopo. libnvcuvid manda i 128 byte di un record più vecchio (la tabella ne vuole 132) e prosegue. Con la misura giusta il comando era già ammesso per la sola scheda del client: in RM controlla i numeri delle schede e non cambia nulla (`cliresCtrlCmdGpuAttachIds`).
- **Comandi del firmware.** Nessuno risponde al posto del firmware. O l'owner li inoltra in una forma tipizzata, con la misura della tabella del firmware e i soli dati in ingresso che il driver scrive, o li rifiuta davvero (errore della ioctl, `RK_RM_QUERY … admitted=0`; per un oggetto `NV2081_BINAPI` anche `RK_RM_BINAPI`).

Comandi che i driver mandano e che ora arrivano a RM o al firmware. Dei comandi del firmware non esiste un header: la forma viene da ciò che le librerie scrivono prima della chiamata e leggono dopo (**Aperto** il significato, dove non è detto).

| Comando | Byte | Chi lo chiede | Che cosa passa | Forma nell'owner |
|---|---|---|---|---|
| `0x20809001` | 8 | libnvcuvid quando apre la scheda (scheda e simulatore); anche libcuda lo contiene | Niente in ingresso; in uscita una maschera di domini di clock | Lettura sul proprio subdevice |
| `0x20809009` | 8 | Come sopra | Niente in ingresso (il firmware lo tiene in cache); in uscita una maschera, di cui si leggono i bit 0, 2 e 3 | Lettura sul proprio subdevice |
| `0x20809064` | 520 | libnvcuvid subito dopo, appena `0x20809009` riceve risposta (simulatore): la sua forma vecchia con un indirizzo, 16 byte, viene resa piatta dentro la libreria. Anche libcuda lo contiene | Flag, numero di voci (al più 32) e le voci in uso da 16 byte: in ingresso il dominio, in uscita i valori | Lettura; passano solo le voci in uso |
| `0x20809063` | 520 | Nessuno finora; le librerie lo costruiscono con lo stesso codice e lo stesso record del precedente | Come sopra | Come sopra |
| `0x2080A028` | 2.192 | libnvcuvid quando apre la scheda (forma piatta di `0x2080a067`, 48 byte con tre indirizzi); anche libcuda e il driver Vulkan lo contengono | Tre parole, due liste di voci da 16 byte (al più 32), un numero e una lista di voci da 36 byte (al più 32) | Lettura; passano le tre parole e le voci in uso |
| `0x2080A006` | 8 | libnvcuvid alla prima immagine di un decoder, accanto a `PERF_NOTIFY_VIDEOEVENT` | Uno zero e 1 oppure 2; nulla in uscita | Ordine sul proprio subdevice, solo con quei valori |
| `0x20808162` | 1 | libcuda | Un byte in uscita | Lettura |
| `0x20808159` | 332 | libcuda e driver Vulkan | Le due voci `0x0c` e `0x25` | Come prima, ma senza più richiedere UVM: il driver Vulkan non lo apre e riceveva `EACCES` |
| `0x20810107` | 2 | Driver Vulkan all'avvio, sul proprio oggetto `NV2081_BINAPI` | Niente in ingresso; il secondo byte è un sì o un no | Lettura, solo su un oggetto `NV2081_BINAPI` del client |
| `0x20810108`, `0x20810109` | 1.376, 176 | libcuda, sul proprio oggetto `NV2081_BINAPI`: il primo a ogni `cuInit` (scheda e simulatore), il secondo ha dodici punti di chiamata e non si è ancora visto | Un numero di 8 byte a `0x550` (a `0xa0` nel secondo) oppure niente; il resto in uscita | Lettura, solo su quell'oggetto; passa solo quel numero. Il firmware riceve una copia piatta: se fosse un indirizzo nessuno potrebbe seguirlo |
| `NV2080 NVLINK_GET_NVLINK_STATUS` (`0x20803002`) | 27.704 | libcuda | Porte NVLink della scheda; in ingresso solo se rileggerne lo stato | Lettura (`NON_PRIVILEGED`, `API_LOCK_READONLY`) |
| `NV0000 SYSTEM_GET_P2P_CAPS_MATRIX` (`0x13a`) | 1.352 | libcuda | Due gruppi di schede e che cosa possono fare tra loro | Lettura sulla radice; i gruppi possono contenere solo la scheda del client |
| `NV0000 OS_UNIX_MEMACCT_GET_LIMITS` (`0x3d0e`) | 1.032 | libcuda | I limiti di memoria del cgroup del chiamante | Lettura sulla radice, solo per «il processo corrente» (`cgroupFd` −1). Con un descrittore resta rifiutata: sarebbe un descrittore del task Linux, che un client non nomina mai, e l'owner non gli apre nessun file di cgroup |

Perché inoltrarli non toglie isolamento: ogni client è un utente Linux senza privilegi con i propri client RM, e RM e il firmware applicano a questi comandi le regole che applicano a qualunque processo (tutti `NON_PRIVILEGED` nelle rispettive tabelle). Per quanto si vede dai punti di chiamata nessuno di questi record contiene un nome di oggetto; l'oggetto a cui vanno è cercato nelle tabelle del client. Per come li usano i driver sono tutte letture tranne `0x2080A006` (la tabella del firmware segna in sola lettura quelli dei clock, `0x2080A028`, `0x20808159` e `0x20810107`; non i due lunghi di `NV2081_BINAPI`). `0x2080A006` cambia qualcosa nella scheda che non sappiamo nominare: libnvcuvid lo manda accanto a `PERF_NOTIFY_VIDEOEVENT`, già ammesso come `PERF_BOOST`, e l'owner lascia passare solo i due valori che manda.

**Liberare un nome che non esiste.** I driver liberano a volte un nome che RM non ha: libcuda lo fa a ogni `cuInit`, subito dopo `GPU_GET_ID_INFO_V2` (scheda e simulatore). Il modulo aperto è compilato con `RS_COMPATABILITY_MODE=1` (`src/nvidia/Makefile`): `serverFreeResourceTree` non trova la risorsa in un client valido e restituisce `NV_OK`. L'owner ora dà la stessa risposta per una propria radice del client, senza chiamare RM (il nome è quello del client, non un handle di RM); prima la ioctl falliva con `EBADF`. RM non legge il genitore indicato in `NV_ESC_RM_FREE`: un genitore sconosciuto non è più motivo di rifiuto.

**Rifiuti che restano**, uguali in simulazione e sulla scheda:

| Richiesta | Perché resta fuori |
|---|---|
| `NV0000 OS_UNIX_MEMACCT_GET_LIMITS` con un descrittore | Sarebbe un descrittore del task Linux del client; con «il processo corrente» è ammesso |
| Comandi del firmware che nessun driver ha mandato finora (per esempio `0x20809062`, `0x2080900a`, `0x20810110`) | Senza una forma tipizzata l'owner non inoltra nulla; il rifiuto è un errore della ioctl, mai uno stato inventato |

**Politiche di condivisione (`NV_ESC_RM_SHARE`, 22 dicembre 2026).** Con questa ioctl un processo dice a RM chi altro può usare un proprio oggetto (`RS_SHARE_POLICY`: tipo, bersaglio, diritti, azione). RM accetta qualunque politica per un oggetto del chiamante (`serverShareResourceAccess`, `clientShareResource`), e così l'owner: ogni tipo che RM conosce viene inoltrato, con i nomi di RM al posto di quelli del client, e la risposta è lo stato di RM nel record. Prima la ioctl falliva con `ENOTTY`, che Linux non dà mai.

Chi beneficia di una politica RM lo decide dopo, quando un altro client RM prova a usare l'oggetto (`resShareCallback`, `cliresShareCallback`, `rmresShareCallback`): `PID` ammette i client RM dello stesso processo (`ProcID`, il tgid), `OS_SECURITY_TOKEN` lo stesso utente o processo (`osValidateClientTokens`), `CLIENT` il client nominato, `ALL` chiunque, `GPU`, `SMC_PARTITION` e `FM_CLIENT` chi sta sulla stessa scheda o partizione o gestisce il fabric. Tra due client di Ready, che sono due task Linux con due utenti diversi (`rk_enter_task`, `Control.c`), le prime due non passerebbero mai; le altre sì. Ma nessuna di queste decisioni viene mai presa tra due client di Ready, perché l'uso non arriva a RM: **la barriera è la traduzione dei nomi fatta dall'owner**. Per usare l'oggetto di un altro un processo deve nominarne la radice o l'oggetto, e ogni nome che un client manda si cerca nelle sue tabelle. I percorsi, uno per uno:

| Dove un client nomina una radice o un oggetto | Che cosa fa l'owner |
|---|---|
| `NV_ESC_RM_DUP_OBJECT` (radice e oggetto di origine) | Radice da `own_root`, oggetto da `object_for` su quella radice (`duplicate_object`) |
| Device con `hClientShare` (spazio di indirizzi condiviso) | Solo una radice dello stesso client (`private_share`) |
| Nomi nei record di allocazione, negli ordini e nelle letture | `own_name`, `object_for`, o la radice stessa (`allocate_shape`, `run_order`, `prepare_info`) |
| Richieste UVM (`REGISTER_GPU_VASPACE`, `REGISTER_CHANNEL`, `MAP_EXTERNAL_ALLOCATION`) | File di controllo, radice e oggetto della stessa sessione (`uvm_object`); l'owner costruisce da sé il record di UVM |
| Esportazione in un file (`OS_UNIX_EXPORT_OBJECT(S)_TO_FD`) | Solo un oggetto proprio in un file proprio (`export_page`) |
| Importazione da un file (`OS_UNIX_IMPORT_OBJECT(S)_FROM_FD`) | Solo da un file che l'owner stesso ha prestato (`RK_LENT_FILE`, `lent_import`): è il prestito dell'immagine di un gioco alla libreria, deciso dall'owner e non da una politica di RM |
| Bersaglio di una politica `CLIENT` | Solo una radice dello stesso client; altrimenti `NV_ERR_INVALID_OBJECT_HANDLE`, lo stato di RM per un bersaglio che non è un client, senza chiamare RM |

Un numero di RM messo da un client in uno di questi posti non viene trovato ([nv_uvm_test.c](../Engine/Backend/tests/nv_uvm_test.c) lo prova dopo aver aperto un oggetto con `ALL`: duplicazione e mappa UVM dall'altro client restano `EACCES`). Gli ordini scalari già ammessi passano a RM il record del client, ma sono record pubblici senza campi che nominano oggetti. Resta un solo posto dove byte scelti da un client arrivano dalla parte di RM senza che se ne conosca il significato: i record che il firmware riceve così come sono (voci di clock e di prestazioni, il numero di 8 byte dei due comandi `NV2081_BINAPI`). Dai punti di chiamata delle librerie nessuno di quei campi è un handle; che cosa ne faccia il firmware non è noto (**Aperto**). Un oggetto che la radice non ha riceve `NV_ERR_OBJECT_NOT_FOUND` (`clientGetResourceRef`), un tipo che RM non conosce `NV_ERR_INVALID_ARGUMENT`: in entrambi i casi RM non viene chiamato, perché quel numero là sarebbe di qualcun altro. Un client che restringe una politica può perdere solo le viste del proprio video che l'owner tiene in custodia, che sono duplicati fatti nel task Linux del client (`make_window`): la vista viene rifiutata.

libcuda la manda da `cuIpcGetMemHandle`: tipo `ALL`, diritto di duplicare, sull'oggetto di memoria (**Simulazione**). RM risponde `NV_OK` e la funzione ora risponde 0 e dà un handle (con `ENOTTY` rispondeva 304). L'handle non serve a un altro client di Ready: per aprirlo (`cuIpcOpenMemHandle`) dovrebbe nominare la radice e l'oggetto di chi lo ha creato. Non provato con due processi. La forma con il controllo (`NV0000 CLIENT_SET_INHERITED_SHARE_POLICY`, tipo `PID`) era già ammessa ed è invariata: in RM è la stessa operazione sulla radice (`cliresCtrlCmdClientShareObject`).

**La misura dei blocchi di memoria (`NV_ESC_SYS_PARAMS`).** Le librerie la leggono da `/sys/devices/system/memory/block_size_bytes` e la passano al driver. Il kernel dell'owner non ha quel file, quindi su una scheda la ioctl non arriva; arrivava solo nel simulatore, che lo fingeva, e ora non lo finge più. Se arriva, va al driver come su Linux, in una richiesta tipizzata con quel solo numero (`RK_UVM_BLOCK_SIZE`), e la risposta è quella del driver. Il driver tiene un solo valore per tutti i processi (`nv_ctl_device.numa_memblock_size`, `nv.c`): il primo che chiama lo imposta, chi ripete lo stesso valore riceve 0, chi ne manda un altro `EBUSY`, e `NV_ESC_NUMA_INFO` lo mostra a tutti. È comune a tutti anche su Linux: un client può quindi fissarlo per gli altri, come un processo qualunque. Con il NUMA della scheda spento, com'è qui, il driver non lo usa per altro. Su un file della scheda il driver risponde `EINVAL`. Prima la risposta era `ENOTTY`.

Un client non ha canali verso un altro: i suoi socket e la sua memoria condivisa POSIX restano nel processo ([File e chiamate di sistema dei driver](#file-e-chiamate-di-sistema-dei-driver)) e nessun client può nominare un oggetto di un altro, qualunque politica di condivisione abbia. L'IPC CUDA tra processi quindi non c'è, anche se `cuIpcGetMemHandle` ora riesce (sulla scheda rispondeva 304 fino al 21 dicembre 2026).

### Memoria gestita

Stato del 22 dicembre 2026, ramo `claude/hw-video`: **verificata sulla RTX 2080 Ti** (TU102, un client e due client insieme); GA102 e AD102 solo in **Simulazione** con la vera `libcuda` 620.85.02. Prima di questo lavoro la `mmap` della memoria gestita era rifiutata e `cuMemAllocManaged` rispondeva 999 (`RK_NV_VIEW_REFUSED … flags=17 offset=1` sulla scheda). I tre ostacoli dell'analisi precedente e come sono risolti:

**1. Lo stesso indirizzo in tre spazi.** Ogni client che usa la memoria gestita ha un secondo task Linux nell'owner, con lo stesso utente del primo, che lascia l'`mm` comune per uno suo, vuoto: un *client mm* ([client-mm.patch](../Engine/Kernel/client-mm.patch), `asm/client_mm.h`). Linux ne tiene VMA e tabelle di pagine come per ogni processo, ma l'host non mappa mai quelle pagine nel processo owner: `set_ptes()` non chiama `mmap_pages_for_ptes()` e la finestra di 2 GiB non c'entra. In quel task l'owner mappa il file UVM del client all'indirizzo dove libcuda lo ha mappato nel processo macOS, con lo scostamento uguale all'indirizzo, come vuole `uvm_mmap`. Due client possono usare lo stesso indirizzo: ognuno ha il suo `mm`. Il task che serve tutte le altre richieste resta nell'`mm` comune, perché le viste RM e la registrazione per indirizzo ne hanno bisogno.

**Le tabelle di pagine.** `pgd_alloc()` di LKL copia `swapper_pg_dir` in ogni `mm`: nello stesso slot del livello più alto delle tabelle stanno gli indirizzi di un processo del Mac e le tabelle del kernel (vmalloc, testo dei moduli), comuni a tutti. Nella prima prova sulla RTX 2080 Ti (22 dicembre 2026, `gate-m1`) i PTE del client mm sono finiti nelle tabelle del kernel e la fine del client mm le ha liberate (`BUG: non-zero pgtables_bytes on freeing mm: -65536`): il client aveva finito bene, ma poi la `mmap` dell'owner è fallita (`EAGAIN`) e il suo device Vulkan pure (`create_device … result=-2`, `RK_DEVICE_DONE … status=-2`). Ora il client mm parte con un livello più alto vuoto e ha tabelle solo sue; il kernel non cerca mai i propri indirizzi in un `mm` utente. Nella seconda prova (`gate-m2`) il `BUG` non c'era più, ma il device dell'owner falliva ancora: due `mmap` dei suoi file NVIDIA rispondevano `EAGAIN`. La causa era nel codice di LKL: `__pte_free_tlb` liberava una tabella di PTE senza il suo distruttore (`pagetable_pte_dtor`), quindi la pagina tornava all'allocatore ancora segnata come tabella di pagine. RM la riceveva per la memoria di sistema dell'owner e `vm_insert_page()` la rifiutava (`page_has_type`), che `nvidia_mmap` traduce in `EAGAIN`. Le tabelle di un `mm` si liberano solo quando un `mm` finisce o si restringe, cosa che prima della memoria gestita non accadeva quasi mai; ora `__pte_free_tlb` fa come `pte_free()`. Questo vale anche per l'`mm` comune. [client_mm_test.c](../Engine/Backend/tests/client_mm_test.c), nel gate, usa il kernel vero senza GPU: con memoria vmalloc già in uso crea un client mm, vi mappa memoria a un indirizzo del Mac, ne toglie metà (una revoca per pagina, pagine in custodia fino alla conferma), lo fa finire, e controlla che prima, durante e dopo il kernel e l'`mm` comune mappino e leggano come prima, quattro volte, senza `BUG`, e che le tabelle di pagine contate dal kernel (`PageTables` di `/proc/meminfo`) tornino al valore di prima. Con i due kernel precedenti riproduce entrambi i guasti: il `BUG`, e 64 KiB di tabelle che non tornano. Altre tre parti: il kernel scrive con `read()` in una pagina di zeri in sola lettura (copia alla scrittura) mentre un altro task tiene il lock `mmap` dormendo e un terzo aspetta di prenderlo per scrivere (con il kernel di prima: `SIGBUS`, il processo cade); il sessantacinquesimo ambito con un tetto (prima: accettato senza tetto); 48 client che tolgono ciascuno la propria pagina con `munmap` prima che uno qualsiasi vada avanti (prima: 16 revoche non attese, il numero oltre le 32 voci). La `munmap` ora ritorna solo dopo la risposta del client (prima subito).

**2. Togliere la vista al client.** Quando Linux toglie un PTE di un client mm (`pte_clear`), il kernel:

- prende un riferimento alla pagina (*custodia*): non torna all'allocatore, né a quel client né a un altro, finché il client non dice di averla lasciata;
- chiama l'owner, che scrive indirizzo e numero d'ordine in una pagina condivisa con il client ([Managed.h](../Engine/Backend/SharedLKL/Managed.h), `RKRevokePage`) e lo sveglia. La chiamata avviene con il lock delle tabelle di pagine preso, quindi non aspetta nulla;
- alla fine di `unmap_mapping_pages()`, dove UVM chiama `unmap_mapping_range()` prima di copiare la pagina, il task aspetta dormendo, come Linux aspetta un TLB shootdown: la CPU di LKL resta libera per tutti gli altri.

Nel client un thread toglie la vista (al suo posto una mappatura senza accesso) e scrive il numero dell'ultima revoca trattata; un thread dell'owner (`managed_pump`, [NVManaged.inc](../Engine/Backend/SharedLKL/NVManaged.inc)) lo porta al kernel (`LKL_SYSCALL_CLIENT_ACK`), che rilascia la custodia e sveglia chi aspetta. Il kernel non accetta conferme oltre l'ultima revoca chiesta, e l'owner entra nel kernel solo per un progresso vero, qualunque cosa il client scriva nella pagina.

Il limite dell'attesa, costanti in `asm/client_mm.h`: al massimo 250 ms per una revoca; ogni attesa sopra 5 ms si somma, e a 1 s in tutto il client è finito. Allora il kernel chiama l'owner (`managed_late`), l'owner termina quel client con `SIGKILL` e nessuno lo aspetta più; le sue pagine restano in custodia finché il suo `mm` esiste. Quello che un client lento o ostile può costare agli altri: le attese di UVM tengono il lock del proprio blocco e, nel caso di un fault della GPU, il servizio dei fault di quella scheda, che è uno per scheda e serve tutti i client che usano memoria gestita su di essa. Quel servizio può quindi restare fermo al più 250 ms per volta e 1,25 s in tutto per ogni client, poi il client non c'è più. Nessun lock globale di UVM o di LKL resta preso durante l'attesa. I client che non usano memoria gestita non passano da lì.

Ordine e pagine vecchie: ogni prestito porta il numero dell'ultima revoca letto insieme al PTE (`LKL_SYSCALL_CLIENT_PAGE`, con la pagina tenuta finché è prestata). Il client scarta una risposta se nel frattempo ha visto una revoca più nuova per quella pagina e riprova. Un client che tiene una vista oltre la revoca vede solo la propria pagina in custodia, o un oggetto VM abbandonato: un blocco da 2 MiB passa a un altro client solo dopo un oggetto nuovo ([Riserva esportabile](#riserva-esportabile)).

**3. Di chi è la pagina.** [0002-nvidia-uvm-client-scope.patch](../Engine/NVIDIA/patches/0002-nvidia-uvm-client-scope.patch) modifica `nvidia-uvm` (sorgente aperto, nessun binario di NVIDIA): lo spazio VA prende l'ambito della riserva dal client mm della sua prima `mmap` (un altro `mm` riceve `EPERM`), e `block_alloc_cpu_chunk()`, da cui passano tutte le pagine CPU della memoria gestita (fault del client, servizio dei fault della GPU, migrazioni, evizioni chieste da RM per un altro client), le prende solo dalla riserva di quell'ambito (`LKL_EXPORT_MANAGED`). Se lì non c'è posto UVM riceve `NV_ERR_NO_MEMORY`, mai una pagina della memoria comune; senza client mm (percorso in process) nulla cambia. Il kernel presta una pagina solo se il suo blocco è di quell'ambito.

**DMA.** Un client che usa memoria gestita ha un tetto per i blocchi della sua riserva: 256 MiB, o `READY_MANAGED_LIMIT_MB` (al più 2048). UVM mappa quelle pagine per la GPU attraverso lo stesso strato DMA di tutto il resto, quindi sotto il tetto comune di 2.147.483.648 byte e i limiti effettivi già scritti. I blocchi tenuti dal client entrano nel conteggio `dma_bytes` del suo programma. Un fault oltre il tetto riceve dal kernel `NV_ERR_NO_MEMORY`, e il client un errore del proprio accesso, come su Linux (**Simulazione**).

**Le chiamate UVM della memoria gestita** (`MIGRATE`, `SET/UNSET_PREFERRED_LOCATION`, `SET/UNSET_ACCESSED_BY`, `ENABLE/DISABLE_READ_DUPLICATION`, `POPULATE_PAGEABLE`, `DISCARD`) sono una forma tipizzata (`RKManaged`) eseguita sul file UVM del client, nel suo client mm; la risposta è quella di UVM. L'unico cambiamento: libcuda chiede un `MIGRATE` asincrono con un semaforo del proprio pool, e i pool qui sono memoria RM del client in un intervallo esterno, che `uvm_api_migrate` non accetta (`uvm_va_range_semaphore_pool_find`). Il client allora chiede la migrazione sincrona e rilascia lui il semaforo, al suo indirizzo, quando la risposta è `NV_OK`.

**Nel client** ([ManagedClient.inc](../Engine/Backend/SharedLKL/ManagedClient.inc)) l'intervallo resta senza accesso finché non viene toccato. Il fault (`SIGBUS`/`SIGSEGV` di macOS, gestore del client o `ready_linux_gpu_user_fault_v1` per chi possiede i gestori, come Wine) diventa `RK_UVM_FAULT`; l'owner risolve il fault nel client mm con il percorso di Linux (il gestore CPU di UVM) e presta esattamente quella pagina, in lettura o anche in scrittura secondo il PTE, dove era il fault. `munmap` o una mappatura fissa sopra un intervallo gestito lo tolgono anche nell'owner. Le viste non passano ai figli.

**Pagine in sola lettura.** Una pagina che Linux mappa in sola lettura (copia alla scrittura, `page_mkwrite`, le copie «read mostly» di UVM) ora lo è anche sul Mac: prima `mmap_pages_for_ptes()` mappava tutto RWX, una scrittura non arrivava mai a Linux e la GPU leggeva dati vecchi (prova in process sulla RTX 2080 Ti, 22 dicembre 2026). Le scritture del kernel in memoria utente (`copy_to_user`, `put_user`, `clear_user`) passano prima dal fault di scrittura di Linux (`lkl_user_write_prepare`, `asm/uaccess.h`), perché LKL non ha correzioni per un fault dentro il kernel. Come il fault di una CPU vera, aspettano il lock `mmap` se un altro task lo tiene: tutti i task tranne quelli di un client mm condividono un solo `mm`, quindi succede (nella prima versione il tentativo falliva in silenzio e la copia scriveva su una pagina in sola lettura del Mac: l'owner sarebbe caduto, con la scheda in quarantena; per di più saltava ogni task con `PF_KTHREAD`, che in LKL hanno tutti i task dell'host tranne il primo, perché `kernel_thread()` li crea). Dove non si può dormire (fault disattivati, interruzione, interruzioni disattivate; `in_atomic()` con `PREEMPT_NONE` e senza contatore di preemption vede solo i contesti di interruzione, non uno spinlock, come su ogni kernel così) una pagina non scrivibile in quel momento fa fallire la copia (`-EFAULT`, i byte non copiati), come un fault con i fault disattivati. Una pagina di una VMA non scrivibile fa fallire la copia, come su Linux. Prima la copia andava comunque, sulla pagina RWX. Chi copia verso l'utente tenendo lui stesso il lock `mmap` si bloccherebbe, come su Linux: nei sorgenti di `nvidia`, `nvidia-uvm`, `nvidia-drm`, `nvidia-modeset` e `amdgpu` non c'è (le copie di `uvm_tools.c` e di `amdgpu_ttm.c` avvengono dopo il rilascio; KFD non è compilato) (**Sorgenti**, da provare con un gioco).

**Limiti che non tacciono.** Un ambito che chiede un tetto e non trova posto (64 tetti) non riceve un client mm: `LKL_SYSCALL_CLIENT_MM` risponde `-ENOSPC` e il client un errore, mai un ambito senza tetto. Le revoche non ancora attese sono annotate per task e client in una tabella di 512 voci (64 client per 8 task che possono revocare); un task aspetta alla fine di `unmap_mapping_pages()` o della propria chiamata di sistema (`munmap`, `mprotect` del task gestito), quindi una voce vive solo durante quella chiamata. Se la tabella fosse piena il client sarebbe trattato come in ritardo e terminato, mai lasciato scrivere su una vista vecchia.

| Prova (22 dicembre 2026, solo CPU) | Risultato |
|---|---|
| Richieste una per una, due client (`UVM_MANAGED_REQUESTS`) | Intervalli allo stesso indirizzo in due client: pagine diverse, ciascuna dalla propria riserva; un indirizzo dell'altro client dà `EFAULT`; il file UVM dell'altro `EBADF` |
| Revoca durante `MIGRATE` verso la GPU, con il client che risponde dopo 30 ms | L'owner aspetta 35 ms; nel frattempo la pagina è in custodia e 40 allocazioni dello stesso client non la danno mai; i dati arrivano alla GPU finta |
| Lettura, poi scrittura della stessa pagina | Prima in sola lettura; la scrittura toglie la vista vecchia (una revoca, confermata) e presta quella scrivibile |
| Tetto di 4 MiB | 64 pagine, la sessantacinquesima riceve `EFAULT`, nessuna pagina comune |
| `cuda_probe`: due array gestiti da 4 MiB, scrittura CPU, consigli, `cuMemPrefetchAsync` verso la GPU, kernel, verso la CPU, lettura, di nuovo verso la GPU e scrittura CPU, consigli tolti, `cuMemFree` | `back_wrong=0 again_wrong=0`; 256 fault, 256 revoche, tutte confermate; nessuna pagina tenuta alla fine. La GPU finta non esegue kernel: la lettura della GPU (`gpu_wrong`) e il risultato del kernel si controllano solo sulla scheda |
| Due client, il primo non risponde mai (`READY_MANAGED_TEST_SILENT=1`) | Dopo 255 ms il kernel lo dichiara in ritardo, l'owner lo termina (`killed=1 exit=9`), 64 pagine restano in custodia fino alla fine del suo `mm`; l'altro client finisce corretto |

| Prova sulla RTX 2080 Ti (22 dicembre 2026) | Risultato |
|---|---|
| `--cuda`: un client, due array gestiti da 4 MiB | `gpu_wrong=0 back_wrong=0 again_wrong=0 kernel_wrong=0`; 320 fault, 384 revoche tutte confermate, la più lunga 66 µs; poi l'owner crea il suo device ed esce con 0 |
| `--cuda-pair`: due client con memoria gestita, kernel GPU sovrapposti per 0,73 s | Corretti entrambi; 384 revoche ciascuno, la più lunga 318 µs |
| `Scripts/test_cuda_inprocess.py`: `cuda_managed_probe.c` in process, da 4 KiB a 64 MiB | 79 passi su 79, compresi accesso concorrente e copie «read mostly» |
| Vulkan Video, NVENC e NVDEC con lo stesso kernel | Come prima |

In tutte: nessuna riga `BUG:` del kernel, scheda rilasciata, bus mastering spento, nessuna quarantena.

**Per rifarle** (in background): la prova CUDA di sempre ora contiene il passo gestito.

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --query "$QUERY" --dma-results "$DMA" --cuda
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --query "$QUERY" --dma-results "$DMA" --cuda-pair --repeat 20000
```

Atteso: `CUDA_PROBE managed bytes=4194304 gpu_wrong=0 back_wrong=0 again_wrong=0 kernel_wrong=0` e `CUDA_PROBE done=0`; `RK_MANAGED_START … status=0`, `RK_MANAGED_BEGIN status=0`, nessun `RK_MANAGED_FAULT_REFUSED` né `RK_MANAGED_FAULT write=`; nella riga finale `RK_MANAGED … late=0 custody=0` e `acked` uguale a `posted`; nessuna riga `BUG:` del kernel; poi il device dell'owner (`RK_DEVICE_DONE … status=0`); `RK_MANAGED_CALL … rm_status=0` per i `MIGRATE` (con `semaphore=1`). Un `rm_status` diverso da 0 su un `MIGRATE` dice che UVM rifiuta qualcosa che la simulazione accetta. **Aperto**: i fault della GPU e le evizioni nel percorso a più processi (la prova chiede sempre la prefetch), Ampere, Ada e Blackwell sulla scheda, un gioco con le pagine in sola lettura, e il limite di 250 ms per un client in buona fede su un Mac molto carico o a corto di memoria.

### Prove

| Prova | Scheda o simulatore | Risultato |
|---|---|---|
| Un client: contesto, copia 4 MiB, callback, PTX, kernel, eventi | RTX 2080 Ti | 0 byte e 0 valori errati, rilascio completo |
| Due client insieme dal servizio (`--service` e due `--join`), seme diverso, 20.000 kernel ciascuno tra due eventi | RTX 2080 Ti | Entrambi corretti; lavoro sovrapposto 1,115 s su 1,13 s; GPU 1.129 e 1.126 ms per processo; picco DMA 450 MB (89 MB per programma); rilascio completo, registri alla base |
| Un client, poi due insieme | Simulatore GA102 (RTX 3090) e AD102 (RTX 4090) | Passano: `cuInit`, contesto, 20 canali, copie, eventi, nessun nome altrui |
| Un client | Simulatore GB202 (RTX 5090) | `cuInit` 100: `libcuda` chiede `HOPPER_USERMODE_A` con `bBar1Mapping=1`, rifiutato. Limite, sotto |
| Due client, uno ucciso dopo il contesto o dopo il kernel | Simulatore TU102 | L'altro finisce, nessun oggetto rimasto |
| Titolo Linux x86-64 nella famiglia per processo (`READY_SEPARATE_WINE=1`, `READY_LINUX_PER_PROCESS=1`): `cuda-linux` al posto di Wine in una copia dell'app, un processo | RTX 2080 Ti, 18 dicembre 2026 | Copie, memset, callback e kernel con 0 valori errati; 139 oggetti su 139 liberati; picco DMA 359 MB; uscita da solo dopo la correzione dell'attesa dei callback, rilascio completo |
| Stesso titolo, due processi dopo `execve`, ciascuno con il proprio driver, seme diverso, 20.000 kernel ciascuno | RTX 2080 Ti, 18 dicembre 2026 | Entrambi corretti; finestre di lavoro sovrapposte (0,771 e 0,783 s); picco DMA 442 MB; rilascio completo, nessuna quarantena |

Riproduzione della prova nella famiglia: compilare `Engine/LinuxWine/tests/cuda_wire.c` per Linux x86-64 con `-DREADY_CUDA_GUEST=1` e collegarlo alla `libcuda.so.1` dell'ospite. Poi, in una copia dell'app con collegamenti fisici (mai nell'app in uso), metterlo al posto di `wine` e `wineserver` e avviare il titolo. Un file `pair.exe` nella cartella del gioco sceglie la coppia. Dopo la prova si rimette Wine al suo posto.

Il simulatore usa la vera `libcuda` contro un RM finto con le risposte di un chip: elenco delle classi dal driver fissato, architettura, unità di una scheda di serie. I semafori dei lavori di calcolo seguono i QMD pubblici di NVIDIA: versione 2 (Turing), 3 (Ampere, Ada), 5 (Blackwell). La GPU finta non esegue kernel.

**Blackwell: non supportata (decisione del 18 dicembre 2026).** `libcuda` vuole la pagina dei campanelli attraverso la BAR1. È una pagina fisicamente comune a tutti, come quella della BAR0, ma passa da una finestra BAR1 che l'owner oggi presta solo per la VRAM in custodia. Senza una scheda Blackwell per provare isolamento e revoca la richiesta resta rifiutata. Neanche Vulkan è provato su Blackwell. Un ripiego col processo singolo, dove la pagina non sarebbe condivisa, è stato considerato e non adottato.

**Ampere e Ada.** Nessuna prova su scheda: l'utente non può collegarle ora. Il simulatore mostra che `libcuda` non chiede altro oltre a quanto sopra.

### Wine ARM64: CUDA e DLSS

Il processo del gioco apre il proprio driver e `nvcuda` usa la `libcuda` accanto al suo ICD (`ready_wine_cuda_symbol`). Un processo figlio della famiglia lo apriva solo alla prima chiamata Vulkan, mentre `nvcuda` chiede `cuInit` già quando viene caricata: ora anche la prima richiesta CUDA apre il driver del processo, con le stesse regole della facciata Vulkan (solo membri della famiglia, mai i programmi di sistema di Wine). Questa correzione è compilata ma non ancora provata sulla scheda (**Aperto**).

Cyberpunk 2077 (gioco 2.5), benchmark integrato, 2560×1440 Ultra senza ray tracing, immagine nella finestra del Mac. RTX 2080 Ti, app pubblicata (6b400cf), 18 dicembre 2026. Una corsa per riga, una subito dopo l'altra. Durante le corse un'altra sessione compilava sullo stesso Mac (carico medio da 1,3 a 6,8).

| Corsa | Fps medi | Minimo | 1% più lento | Mediana | 99° percentile | Core CPU | Picco DMA |
|---|---|---|---|---|---|---|---|
| Senza upscaler | 42,62 | 33,9 | 27,4 | 23,09 ms | 33,43 ms | 4,13 | 1.183.727.616 byte |
| DLSS Qualità (`DLSSEnabled=true`) | 45,31 | 37,5 | 26,6 | 22,01 ms | 32,54 ms | 4,38 | 1.147.125.760 byte |

Il gioco è il processo che ha aperto il driver (`READY_SHARED_CLIENT join=0`), con nvidia-uvm caricato dall'owner. In entrambe: `openpci_released=1`, bus mastering spento, finestre BAR1 restituite (`RK_WINDOW clean=1`), `open=0 quarantined=0`. A questa risoluzione il gioco usa più di 4 core e il guadagno di DLSS è piccolo; una corsa sola non basta per il punto 1%.

### Wine Linux x86-64

Un processo Linux x86-64 di un titolo non ha un driver NVIDIA per x86-64: ha quello arm64 del proprio processo Darwin, aperto come per Vulkan. Ora gli arriva anche CUDA ([ReadyLinuxCuda.h](../Engine/LinuxWine/bridge/ReadyLinuxCuda.h)). Stato: **Simulazione**, nessuna prova sulla scheda.

- **Ospite.** [cuda/guest.c](../Engine/LinuxWine/cuda/guest.c) diventa `libcuda.so.1` x86-64, accanto a `libvulkan.so.1` in `/opt/ready-vulkan`. Ogni chiamata è un messaggio `READY_LINUX_CUDA` attraverso la stessa trappola di FEX.
- **Host.** [ReadyLinuxCudaHost.c](../Engine/LinuxWine/cuda/ReadyLinuxCudaHost.c) gira nel processo che ha l'ospite, sul thread dell'ospite che chiama, quindi il contesto corrente di CUDA segue il thread come su Linux. Usa la `libcuda` del client (`ready_linux_cuda_open_v1`, `ready_linux_cuda_symbol_v1`). Ammissione e driver sono gli stessi di Vulkan, una volta per processo.
- **Oggetti.** Contesti, stream, eventi, moduli e funzioni sono numeri di una tabella dell'host, con il loro tipo. Un numero falsificato o di un altro tipo riceve `CUDA_ERROR_INVALID_HANDLE` (400) senza toccare nulla di nativo.
- **Memoria.** Quella dell'ospite si legge e si scrive solo con le copie controllate di LKD. Per CUDA è memoria «pageable»: una copia da lì passa da un buffer, una copia verso lì finisce prima del ritorno, come CUDA prescrive anche per le versioni asincrone. `cuMemAllocHost` mette le pagine del driver a un indirizzo riservato dall'ospite con l'alias del motore (`ready_linux_alias_v1`); le copie da e verso quell'area vanno dirette al driver, anche asincrone.
- **Kernel.** Numero e dimensione dei valori vengono da `cuFuncGetParamInfo` della funzione, non dall'ospite. È accettata anche la forma impacchettata di `extra`, fino a 4 KiB.
- **Richiami.** `cuStreamAddCallback` e `cuLaunchHostFunc` girano su un thread dell'ospite che li aspetta (`READY_CUDA_CALLBACK_WAIT`). Il codice nativo non chiama mai codice dell'ospite. Una risposta vale solo per un richiamo che quel thread ha preso. L'attesa dura al massimo 500 ms (`READY_CUDA_CALLBACK_IDLE`). Poi il thread torna all'ospite e fa una chiamata di sistema, dove un processo che termina lo raccoglie. Con un'attesa senza limite, nella famiglia per processo `ReadyFinishWorkers` aspettava quel thread per sempre: è successo sulla 2080 Ti il 2026-12-18, dopo una prova CUDA riuscita.
- **Copie da `fork()`.** Un processo nato da `fork()` senza `execve` non ha driver: CUDA gli risponde «nessun dispositivo», come Vulkan.
- **Fuori.** Memoria gestita (801), le tabelle private di `cuGetExportTable` (801, quindi niente programmi costruiti con il runtime CUDA), grafi, IPC. Wine 12 Linux non ha ancora `nvcuda`, `nvapi` né `nvngx`, e il filo Vulkan non porta `VK_NVX_binary_import`, `VK_NVX_image_view_handle` e `VK_NV_low_latency2`: DLSS non c'è su questo percorso (**Aperto**).

[cuda_wire.c](../Engine/LinuxWine/tests/cuda_wire.c) prova il percorso senza FEX, LKD né scheda: il codice di `guest.c` compilato per il Mac parla con l'host attraverso gli stessi messaggi, e dietro c'è la vera `libcuda` di un client dell'owner simulato. Su TU102 e GA102, un programma e poi due insieme: copie da memoria «pageable» a «pinned» e ritorno, 0 byte errati, richiami 42 e 7 sul thread dell'ospite, kernel con quattro valori, eventi, rifiuti di un numero falsificato (400) e della memoria gestita (801). Lo stesso file, compilato per Linux x86-64 con `READY_CUDA_GUEST`, è il programma per la scheda: `cuda-linux` per un processo, `cuda-linux pair N` per due copie di sé dopo `execve`, ognuna con il proprio driver.

### Riproduzione

Preparazione solo CPU, come sopra; esegue anche le tre generazioni simulate:

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --nv-archive "$NVIDIA_SOURCE"
```

L'esito atteso contiene `ok libcuda on a made-up ga102`, `… ad102`, `… gb202 stops where documented` e `ok Linux x86-64 CUDA path` per `tu102` e `ga102`. Sulla scheda, in background fino al termine, prima un client e poi due:

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --query "$QUERY" --dma-results "$DMA" --cuda
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --query "$QUERY" --dma-results "$DMA" --cuda-pair --repeat 20000
```

Il secondo scrive `cuda-pair.json` con la sovrapposizione misurata. Servizio e programmi devono stare nella stessa sessione: macOS non dice il gruppo di un processo di un'altra sessione e il servizio rifiuta l'ingresso (motivo 6). Per tornare alla versione stabile: il ramo `codex/per-process-eac` (6b400cf).

## AMD

Stato del 18 dicembre 2026, ramo `codex/per-process-amd`. Su AMD l'owner serve client con un RADV proprio, come su NVIDIA: Wine ARM64, Wine x86-64 e la libreria sul monitor diventano clienti della stessa acquisizione. Provato in **Hardware** sulla Radeon RX Vega 64 (`1002:687f`, Razer Core X, amdgpu del kernel 7.3.8, RADV di Mesa 26.3.1, DEXT 1.30/93), con l'immagine sul Mac e sul monitor della scheda (DP-2, 3840×2160 a 120 Hz). La RX 580 è **Aperta**.

### Richieste

Il client non ha un render node. [AMDClient.inc](../Engine/Backend/SharedLKL/AMDClient.inc) intercetta le chiamate del suo RADV e le manda all'owner come richieste tipizzate. [AMDSession.inc](../Engine/Backend/SharedLKL/AMDSession.inc) le esegue sul render node che il task Linux del client ha aperto come utente senza privilegi. Ogni client ha quindi il proprio file DRM, con contesti, spazio GPUVM e handle GEM suoi, come due processi su Linux.

- [AMDRequests.h](../Engine/Backend/SharedLKL/AMDRequests.h) elenca 30 richieste, con dimensioni e campi puntatore. Tutto il resto viene rifiutato: `GEM_USERPTR`, `VM`, `SCHED`, code utente, `SET_CLIENT_CAP`, nomi globali (`FLINK`/`OPEN`) e ogni richiesta di modalità. `GEM_OP` ammette solo le due letture; `CTX` solo le operazioni da `ALLOC` a `GET_STABLE_PSTATE`; `INFO` solo le domande di un render node. Un IB `SECURE` viene rifiutato.
- L'owner copia argomenti, liste e catene `CS` in memoria propria prima di chiamare il kernel e ricostruisce i puntatori. Un client non può fargli leggere o scrivere altro che i propri dati.
- Le attese (`WAIT_CS`, `WAIT_FENCES`, `GEM_WAIT_IDLE`, syncobj) arrivano al kernel senza timeout. Se non sono soddisfatte, il client dorme sulla propria pagina degli eventi, armata con un eventfd (`SYNCOBJ_EVENTFD`) guardato dall'owner. Il canale resta libero per gli altri thread del client.
- dma-buf, sync file e syncobj esportati restano file dell'owner: il client ne riceve un numero, può reimportarli nel proprio render node e, per i sync file, fonderne due.
- `SYNC_IOC_MERGE` è l'unica richiesta su un file che non è il render node. RADV la usa quando un invio contiene solo attese, senza lavoro (`radv_amdgpu_cs_submit_zero`): fonde l'attesa con la fine del lavoro precedente della coda e **ignora la risposta**. Un rifiuto non dà quindi un errore: l'attesa sparisce e la coda parte prima che l'altra abbia finito. Fino al 24 dicembre 2026 il client rispondeva `ENOTTY` a ogni file diverso dal render node, senza traccia. Ora l'owner fonde i due file e ogni altro rifiuto viene scritto (`RK_AMD_REFUSED type= nr= size= file=`).
- `sysfs` e `/dev/dri` sono un insieme chiuso di nomi: il dispositivo della scheda, `renderD128` e `card0` solo per i nomi, nessun'altra parte del filesystem di LKL.
- `amdgpu_drm.h` dichiara `GEM_VA` in sola scrittura, ma Mesa la invia in lettura e scrittura e Linux la accetta. Anche la tabella la accetta così.

### Memoria

Nessuna finestra BAR arriva a un client. All'owner il kernel dice la VRAM visibile; al client l'owner risponde che è zero (`INFO` su memoria, VRAM e `DEV_INFO`). Un buffer VRAM non marcato `NO_CPU_ACCESS` viene creato in GTT, perché il client potrebbe mapparlo: RADV mappa la propria arena degli shader senza chiedere l'accesso. La VRAM marcata `NO_CPU_ACCESS`, cioè la memoria device-local dei giochi, resta in VRAM.

Un buffer GTT nasce nello scope del client: la patch della riserva esportabile lo prende dai blocchi di quel client e, con lo scope rigido (bit 31), fallisce invece di usare la RAM comune. Una vista CPU (`AMDGPU_GEM_MMAP`) viene concessa solo se ogni pagina sta nella riserva e appartiene allo scope del client. TTM inserisce le pagine al fault e `MAP_POPULATE` non le raggiunge (`VM_PFNMAP`): l'owner le fa entrare una per una con il fault utente di LKL sul proprio thread e prosegue dopo l'ultima che TTM ha inserito, così nessuna pagina viene contata due volte. Poi presta solo quelle pagine con la stessa concessione Mach di NVIDIA.

Il budget DMA resta uno solo per owner, libreria e client: `READY_DMA limit=2146435072`, con il limite prudenziale della funzione PCI.

Su Vega (`1002:687f`, OpenPCI 1.30/93) l'allineamento DMA richiesto da NVIDIA UVM portava una registrazione di RAM da 2 MiB a 4.177.920 byte, inclusa la parte iniziale aggiunta per allineare l'indirizzo sul bus. Con le pagine da 64 KiB di amdgpu la stessa richiesta occupava 2.146.304 byte. La selezione dipende dal vendor PCI del dispositivo aperto. Il tetto, la riserva e le regole per gli import esterni restano invariati.

Per Direct3D 12 [vkd3d-proton](../Engine/Windows/patches/upload-staging.patch) separa l'indirizzo CPU dei grandi buffer UPLOAD dalla memoria della GPU. Con Wine Darwin e Wine Linux il [percorso ottimizzato](../Engine/Windows/patches/cached-upload-staging.patch) è attivo di default sulle schede discrete AMD con RADV e NVIDIA con il driver proprietario. Per ogni buffer occorrono VRAM privata compatibile e memoria visibile alla CPU su heap di al massimo 2 GiB. La presenza di VRAM compatibile già visibile alla CPU esclude questa copia. Restano i limiti sulle allocazioni UPLOAD da 2 a 256 MiB e le esclusioni per memoria condivisa o importata.

La copia sulla GPU consuma VRAM. La CPU usa pagine Windows con `MEM_WRITE_WATCH`. Prima di ogni `ExecuteCommandLists` la coda interna controlla le scritture, anche se il programma mantiene il puntatore mappato. I 16 buffer di trasferimento da 4 MiB vengono allocati alla prima necessità. Il semaforo della coda deve confermare il completamento prima di ogni riuso. I 64 MiB limitano questi buffer per dispositivo D3D12. Il budget DMA rimane condiviso con tutte le altre allocazioni.

Per le pagine da 4 KiB scritte spesso la CPU conserva una copia esatta dell'ultimo invio. Salta le pagine identiche e raggruppa le righe contigue da 64 byte che sono cambiate. Il limite è di 16 MiB di copie per dispositivo più gli indici e 8 byte per pagina tracciata. Quando la cache è piena le altre pagine continuano a usare la copia ordinaria. La [scansione di Wine Darwin](../Engine/Wine/patches/0013-darwin-write-watch.patch) salta gruppi di 16 pagine intatte.

Per le copie esplicite il [filtro degli intervalli](../Engine/Windows/patches/explicit-upload-ranges.patch) registra i byte sorgente di `CopyBufferRegion`, `CopyResource` e delle copie da buffer a texture a colori su un solo piano. Tiene conto degli offset degli heap, dei blocchi compressi, del riquadro effettivo e della distanza tra righe e sezioni. A `Close` unisce gli intervalli contigui o sovrapposti dello stesso buffer Vulkan. A ogni invio li riunisce tra le liste e rilegge le pagine interessate. `Reset` scarta gli intervalli. Funziona anche sulle code DIRECT e COMPUTE se gli accessi agli UPLOAD sono determinabili.

Le pagine escluse conservano la segnalazione di scrittura. Sulle pagine lette in parte si copia solo la porzione richiesta. Se una pagina contiene [intervalli separati](../Engine/Windows/patches/sparse-upload-coverage.patch), una maschera ricorda quali byte sono già stati trasferiti. Così un secondo invio delle stesse righe di una texture può evitare la copia, anche se la CPU ha scritto tra una riga e l’altra. Alla prima lettura completa la coda può trasferire l’intera pagina per includere anche le parti mancanti.

Gli indici degli intervalli occupano 64 KiB sulle architetture a 64 bit. Le maschere si allocano al primo intervallo disgiunto, in gruppi da 32 KiB fino a 2 MiB di memoria CPU per dispositivo. Se l’allocazione fallisce, gli slot sprovvisti di maschera conservano un solo intervallo e le altre scritture restano segnalate. Con la cache sotto pressione si recuperano gli slot inutilizzati da oltre 128 invii senza riarmare le pagine corrispondenti.

Basta una lista con draw, dispatch, descrittori associati tramite `SetDescriptorHeaps`, predicazione, bundle, comandi indiretti o accesso diretto al command buffer Vulkan per controllare tutte le allocazioni dell'intero invio. Vale anche per risorse sparse, copie ambigue, memoria insufficiente o più di 4.096 intervalli registrati. Il mirror dei descrittori, le attese sulle altre code e le fence rimangono attivi. Per confrontare la cache con la scansione completa usare `VKD3D_CONFIG=no_upload_ranges`.

Se la creazione di uno shader fallisce per mancanza di memoria, [RADV](../Engine/RADV/radv-pipeline-allocation.patch) restituisce un errore e non salva una pipeline incompleta. Le vecchie voci senza dati né shader vengono scartate alla lettura. La cache resta attiva.

La [prova di rilettura](../Engine/Windows/tests/upload_staging.cpp) mantiene mappato un buffer di 12 MiB. Verifica riscritture identiche, cambiamenti separati sulla stessa pagina, riuso dei buffer temporanei e ripresa dopo 128 invii senza scritture. Con `--placed` usa gli ultimi 12 MiB di un heap da 128 MiB. La [ricetta di build e verifica](BUILD_READY_STACK.md#direct3d-12-uploads-on-external-cards) include i controlli senza scheda, i messaggi attesi e le opzioni `VKD3D_CONFIG=upload_staging` per la copia ordinaria e `VKD3D_CONFIG=no_upload_staging` per il DMA diretto.

### Prove sulla Vega 64

| Prova | Esito |
|---|---|
| Wine ARM64: lanciatore Win64 e `draw.exe`, ciascuno con il proprio RADV, immagine sul Mac | 120 frame su 120, 0 errori; i 4 programmi di sistema (wineboot, services, winedevice, explorer) restano sulla facciata; 163 viste, tutte dalla riserva dello scope; file 81/81 e 98/98; fine in 16 s |
| Rocket League, Wine x86-64, menu principale, 2560×1440 sul Mac, presentazione automatica | 59,97 fps (mediana 16,69 ms, p99 18,3 ms), 0,66 core; il gioco è un processo della famiglia con 183.782 richieste e 109 viste; `Found D3D11 adapter 0: Radeon RX Vega`, `[EAC][Client] Init: registered`, `bAntiCheatEnabled=(True)`; picco DMA 450 MB |
| Cyberpunk 2077, benchmark interno, Wine ARM64, 2560×1440 Ultra senza RT né upscaler, sul Mac | 26,46 e 26,95 fps medi in due corse (minimo 20,4 e 21,3, p99 57,8 ms nella prima); 748.694 richieste, 2.352 viste (933 MB); picco DMA 1,57 GB su 2,15 GB |
| Stesso benchmark, percorso AMD precedente (app del ramo `codex/per-process-eac`, Wine tiene la scheda) | 21,04 fps medi (minimo 17,0, p99 69,5 ms) |
| Acquisizioni di fila senza spegnere il box | 16 nella stessa mattina, tutte `open=0 quarantined=0` alla fine: 15 con la prova completa, una con il rilascio di emergenza (vedi sotto) |
| Ready chiuso durante il benchmark, «Chiudi sessione» | Il gioco esce da solo (stato 3), l'owner rilascia con la prova completa |

Le corse con la prova completa hanno chiuso con `lkl_halt=0`, `bus_master_off=1`, `openpci_released=1`, `uncertain=0` e la scheda `open=0 quarantined=0`. La differenza di Cyberpunk viene da due corse contro una, con le stesse impostazioni e lo stesso flusso verso il Mac (3840×2160): è misurata, ma la causa non è stata isolata.

### SIGTERM all'owner

Una volta l'owner ha ricevuto SIGTERM a gioco avviato, quando Ready è stato chiuso per errore. Il servizio ha un gestore che chiude i programmi e poi rilascia con la prova completa, ma il thread di emergenza di `ready_linux_gpu.c` guarda lo stesso segnale con kqueue e ha rilasciato subito: kernel fermato in 136 ms, IRQ chiuso con errore (`rescue_irq_close status=-12`), bus mastering spento prima di togliere le mappature, `termination release released=1`, nessuna quarantena. La sessione successiva sulla Vega non ha ricevuto nessun interrupt (`bridge_irq triggers=0`): amdgpu è andato avanti con il controllo di riserva delle fence ogni 500 ms (120 frame in 67 s). Quella dopo era di nuovo normale (634 interrupt), senza spegnere il box.

Ora `ReadyGPUOwner --service` chiama `ready_linux_gpu_termination_grace_v1(30000)`: il thread di emergenza aspetta fino a 30 s il rilascio del servizio e interviene solo se la scheda è ancora tenuta. La correzione è compilata e installata; la chiusura successiva di Ready durante il gioco non ha mandato SIGTERM all'owner, quindi questo percorso è provato solo nel codice.

### Sul monitor della scheda

La libreria sul monitor e il gioco sono clienti dello stesso owner: un solo avvio del kernel, una sola modalità (3840×2160 a 120 Hz, la preferita del monitor), il gioco va allo scanout come dma-buf del proprio RADV (`RK_SCANOUT_IMPORT dma-buf modifier=0x200000004801a01`). Il menu di Ready sopra Rocket League (`READY_GAME_MENU_TEST=80,6,2`) è stato composto dalla libreria per 1.382 frame, poi il gioco è tornato in scanout diretto e alla fine la libreria è tornata. Un lanciatore Win64 e `draw.exe` sul monitor: 120 flip su 120.

Prima di questo, la libreria AMD disegnava nel processo di Ready e restituiva la scheda a ogni gioco. Il monitor riceveva quindi, per ogni gioco, due caricamenti del driver, due rilevazioni e due modalità diverse (1920×1080 a 60 Hz e 3840×2160 a 120 Hz). Dopo alcune sessioni il monitor restava nero, acceso, fino a quando gli si toglieva la corrente. Tre correzioni:

- la libreria sceglie la scheda AMD esatta come già faceva con NVIDIA, quindi entra nell'owner (`DisplayLibraryProbe.swift`);
- `amdgpu.dcdebugmask=0x200000` (`DC_SKIP_DETECTION_LT`): a ogni caricamento amdgpu non addestra più il collegamento per prova durante la rilevazione (`dp_verify_link_cap_with_retries`). Un PC lo fa una volta per accensione, Ready a ogni sessione. Il cambio di modalità addestra comunque, con il ripiego;
- niente DDC/CI su DisplayPort, né con amdgpu né con NVIDIA: lo stato viene dal DPCD. Su HDMI, 50 ms tra una risposta DDC/CI e la richiesta seguente, come chiede la specifica.

Lo spegnimento era già corretto, come in Linux: `dp_disable_link_phy` scrive `SET_POWER = D3` prima di spegnere l'uscita, e l'FLR arriva dopo. Dopo le correzioni il monitor si è acceso subito (visto dall'utente) e nelle sei sessioni seguenti, tre con il monitor, il collegamento è rimasto integro (`link_status=0`, nessun flip rifiutato).

### 4K senza vsync, monitor e Mac

Vega 64, una corsa per riga, sensori di amdgpu ogni 2 s (`READY_AMD_SAMPLE_MS`) sui campioni con la GPU occupata; mediana e, tra parentesi, massimo.

| Gioco e uscita | fps | Tempi | GPU | Memoria | Utilizzo | Potenza | Temperatura |
|---|---|---|---|---|---|---|---|
| Rocket League, menu, monitor, Mailbox | 217,4 (218,4 nella prova precedente) | mediana 4,59 ms, p99 4,91 ms | 1550 MHz (1573) | 945 MHz | 100 % | 239,5 W (241) | 61 °C (66) |
| Rocket League, menu, Mac, PyroWave 3840×2160 | 190,4 | mediana 4,66 ms, p99 7,27 ms | 1561 MHz (1587) | 945 MHz | 100 % | 239 W (241) | 60 °C (65) |
| Cyberpunk 2077, benchmark Ultra senza RT né upscaler, monitor | 14,35 (minimo 12,1) | p50 71,3 ms, p99 89,2 ms | 1520 MHz | 945 MHz | 99 % | 239 W (242) | 59 °C (63) |
| Cyberpunk 2077, stesso benchmark, Mac, PyroWave 3840×2160 | 13,83 e 13,79 (minimo 11,4 e 11,3) | p50 73,8 ms, p99 92,8 ms | 1526 MHz (1614) | 945 MHz | 99 % | 238 W (241) | 60 °C (64) |

La GPU è sempre al limite di potenza (circa 240 W) con frequenza media 1520–1560 MHz. La codifica PyroWave usa la stessa GPU: costa il 12 % in Rocket League e il 4 % in Cyberpunk.

### Limiti

- `GEM_USERPTR` è rifiutata: il kernel userebbe memoria di un processo del Mac che LKL non possiede. Cyberpunk la chiede 8 volte e ripiega da solo.
- Senza `READY_ELF_CACHE_HOME` la cache degli shader di RADV su disco va nella home Linux del client (`.cache`), non provata con RADV. Ready imposta `READY_ELF_CACHE_HOME` nelle proprie sessioni.
- I buffer di caricamento e i command buffer di RADV stanno in GTT: la GPU li legge attraverso il collegamento. Tre opzioni ne riducono il costo, e Ready le accende da solo per i giochi sulle schede elencate in [ready_radv_vram.h](../Engine/Backend/src/ready_radv_vram.h), per ora solo la Vega 64 (`1002:687f`):
  - gli shader in VRAM, con `dmashaders` di RADV: ce li porta il motore di copia della scheda. Cyberpunk 2560×1440 Alto sul monitor HDMI: 33,8 → 35,6 fps.
  - i segnali di fine lavoro delle barriere in VRAM, con `eopvram` ([radv-eop-fence-in-vram.patch](../Engine/RADV/radv-eop-fence-in-vram.patch)): su Vega, RDNA 1 e RDNA 2 ogni svuotamento delle cache di colore o profondità scrive un segnale e lo aspetta con la scheda ferma. Dopo una barriera che svuota la L2 quell'attesa attraversa il collegamento: 1,2 µs. Con l'opzione ogni command buffer ha un piccolo buffer in VRAM senza accesso della CPU. Le barriere normali della RX 580 non usano il segnale; RDNA 3 e successive contano sulla scheda.
  - la L2 svuotata solo della memoria normale, con `ncl2` ([radv-gfx9-nc-l2.patch](../Engine/RADV/radv-gfx9-nc-l2.patch)): il processore dei comandi legge i command buffer attraverso la L2, con un tipo di memoria diverso (`MTYPE_UC`) da tutto il resto (`MTYPE_NC`). Una barriera che svuota l'intera L2 aspetta anche il pezzo di command buffer in arrivo dal Mac, 1,8 µs con la scheda ferma. Limitata a `MTYPE_NC` svuota gli stessi dati e non aspetta. La L1 va svuotata con un pacchetto a parte: insieme, la scheda non svuota né l'una né l'altra. Solo Vega, solo coda grafica.

  Misura del 25 dicembre 2026, Vega 64, Cyberpunk 2560×1440 Alto sul monitor HDMI, corse di fila: 34,15 fps senza `eopvram` e `ncl2`, 34,59 con la prima, 34,74 con entrambe. Sono 0,28 e 0,41 ms in meno a fotogramma; 26 e 29 finestre di 2 s su 32 più veloci. Una prova di coerenza sulla scheda (dati scritti dal Mac e dagli shader, letti da shader, costanti e Mac; colore, profondità e stencil compressi; 14 casi per 20 giri) non ha trovato dati vecchi; la stessa prova senza svuotamento della L2 li trova in ogni giro. Senza scheda i pacchetti si controllano con `test_nvidia_lkl.py --mesa-source`.

  `READY_AMD_SHADER_VRAM`, `READY_AMD_SIGNAL_VRAM` e `READY_AMD_NC_L2`, `1` o `0`, scelgono per qualsiasi scheda e programma; quello che l'utente mette in `RADV_PERFTEST` resta. L'owner dice a ogni programma che cos'è con `READY_SHARED_ROLE` (`game`, `library`, `recorder`): la libreria e il registratore restano come prima. Sulla RX 580 nessuna è stata provata.
- Il kernel in uso prima del 24 dicembre 2026 aveva barriere di memoria solo per il compilatore, su un processore arm64 (`Engine/Kernel/host-barriers.patch`). Quelle vere valgono per amdgpu e per i moduli NVIDIA, che vanno ricompilati insieme al kernel. Nessun guasto osservato è stato attribuito con certezza a questo difetto.
- Rilascio con l'owner morto: non ripetuto, perché richiederebbe di ucciderlo. La DEXT 1.30/93 lo aveva già mostrato sulla Vega.
- RX 580: limiti di memoria (DART di circa 2 GB, `gttsize` onesto) non provati con più processi.

### Riproduzione

Offline, senza scheda: il gate NVIDIA (sotto) compila anche il codice AMD. In più:

```sh
clang -std=gnu11 -Wall -Wextra -Werror -I"$MESA/include/drm-uapi" -IEngine/Backend/SharedLKL \
  Engine/Backend/tests/amd_requests_test.c -o /tmp/amd_requests && /tmp/amd_requests
```

Atteso: `AMD_REQUESTS failures=0`. `export_reserve_test` stampa `ttm_scoped=1 strict=1`.

RADV su schede finte ([radv_offline.c](../Engine/Backend/tests/radv_offline.c)): il driver vero, caricato come in un gioco, trova una scheda descritta dalla tabella di Mesa e un piccolo amdgpu che risponde alle sue chiamate. I command buffer inviati vengono riletti pacchetto per pacchetto e i segnali delle barriere eseguiti: un'attesa senza segnale, un segnale che parte da un valore vecchio, un buffer fuori dall'elenco dell'invio o uno mai liberato fanno fallire la prova. Non dice nulla sulla velocità né sull'immagine. Con il profilo AMD e i sorgenti di Mesa 26.3.1 con le patch di Ready:

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --nv-archive "$NVIDIA_SOURCE" \
    --amd-profile "$AMD_PROFILE" --mesa-source "$MESA"
```

L'esito atteso contiene `ok RADV on made-up cards: 11 runs`.

Sulla scheda, in background fino al termine: `READY_AMD_TRACE=1` scrive ogni richiesta, buffer e vista sullo stderr dell'owner e del client, anche nelle corse silenziose. Per tornare al percorso precedente basta l'app del ramo `codex/per-process-eac`. Per i titoli Linux, `READY_LINUX_PER_PROCESS=0` riporta a un solo processo che disegna.

## Decodifica e codifica video

Ramo `claude/hw-video`, 21 dicembre 2026. Le parti nel driver e nell'owner; che cosa arriva oggi ai giochi è in fondo.

**NVIDIA.** L'owner ammette i motori video del driver fissato (`g_gpu_class_list.c`) con le regole di copia e 3D: solo dentro un canale del client e senza nomi nel record.

| Motore | Turing (TU10x, TU116) | TU117 | Ampere (GA10x) | Ada (AD10x) | Blackwell (GB20x) |
|---|---|---|---|---|---|
| Decodifica (NVDEC) | `C4B0` | `C4B0` | `C7B0` | `C9B0` | `CFB0` |
| Codifica (NVENC) | `C4B7` | `B4B7` | `C7B7` | `C9B7` | `CFB7` |

Perché un client resta isolato: il motore lavora solo attraverso lo spazio di indirizzi GPU del canale che lo contiene, cioè del client. Il canale nasce già con il tipo del motore (`engineType`) e RM rifiuta un oggetto di un altro motore. Il contesto del motore lo crea RM nel gruppo del client e lo libera con lui, come quello del 3D. L'unico campo del record con effetto sugli altri, `prohibitMultipleInstances`, prenoterebbe il motore per un solo processo: deve essere zero. Le capacità (`NV0080 NVENC_GET_CAPS`, `NVDEC_GET_CAPS_V2`) erano già ammesse: il driver annunciava già il video e poi falliva alla creazione del motore.

Con la stessa regola e lo stesso record (`NV_NVJPG_ALLOCATION_PARAMETERS` e `NV_OFA_ALLOCATION_PARAMETERS` hanno i campi di quello di NVDEC, asserzione statica in [NVGraph.h](../Engine/Backend/SharedLKL/NVGraph.h)) l'owner ammette dal 21 dicembre 2026 anche JPEG (`C9D1` su Ada, `CFD1` su Blackwell) e flusso ottico (`C7FA` su Ampere, `C9FA` su Ada, `CFFA` su Blackwell): solo dentro un canale del client, `prohibitMultipleInstances` a zero. Nessuna prova su scheda: la 2080 Ti non li ha.

La sessione software di NVENC (`NVENC_SW_SESSION`, `A0BC`, sotto il subdevice) è ciò che un codificatore racconta a RM per l'elenco di `nvidia-smi`: codec, dimensioni e, nella versione 1, un buffer di tempi in memoria del client che RM mappa per sé in sola lettura (12 KiB, `nvencsession.c`). libnvcuvid contiene il codice per crearne una di versione 1, con 12 KiB di memoria propria. L'owner la ammette con il record esatto: versione 0 senza memoria oppure versione 1 con una memoria che il client stesso ha allocato (pagine, memoria di sistema o VRAM, di almeno 12 KiB), cercata nelle sue tabelle. Dei due comandi di aggiornamento quello vecchio (`NVA0BC_CTRL_CMD_NVENC_SW_SESSION_UPDATE_INFO`) ha nel record l'indirizzo di una lista di tempi: passa solo come lo manda libnvcuvid, con zero tempi e nessun indirizzo, e in quel caso non lascia nemmeno il processo del client. Quello nuovo (`…_UPDATE_INFO_V2`) contiene la lista, al più 60 voci come vuole RM. Le letture delle sessioni di tutti i processi (`NV2080 GPU_GET_NVENC_SW_SESSION_INFO` e simili) restano rifiutate: mostrerebbero a un client i processi degli altri, e nessun driver le chiede. **Simulazione**; sulla scheda di oggi la sessione non è stata chiesta.

**AMD.** L'owner non guarda il motore di un invio (`ip_type`): UVD, VCE e VCN passano come la grafica e il kernel controlla ogni indirizzo. `INFO VIDEO_CAPS`, `HW_IP_INFO` e `FW_VERSION` erano già ammesse. Mancava RADV:

- [build-linux.sh](../Engine/RADV/build-linux.sh) compila H.264, H.265, AV1 (decodifica e codifica) e VP9 (decodifica). Il valore predefinito di Mesa, `all_free`, lascia fuori H.264 e H.265.
- RADV accende da sé il video solo sulle code che sanno scrivere in memoria (VCN 2 e successive con firmware recente). UVD (Polaris, Vega) e il firmware VCN più vecchio decodificano allo stesso modo, ma la loro coda non segnala un `VkEvent`: Mesa li tiene dietro `RADV_EXPERIMENTAL=video_decode,video_encode`. Ready lo imposta prima di caricare RADV ([ready_radv_video.h](../Engine/Backend/src/ready_radv_video.h)), salvo un valore dell'utente. `READY_GPU_VIDEO=off` nasconde invece code ed estensioni video (`RADV_DEBUG=novideo`).
- RADV non ha un codificatore VCE: Vega 64 e RX 580 decodificano soltanto. La codifica Vulkan c'è dalle schede con VCN (RDNA).

**Presentazione.** Il layer di Ready aggiunge code proprie in una famiglia di solo calcolo e di solo trasferimento. Una famiglia video o di flusso ottico non viene mai scelta, anche se dichiara il trasferimento.

**Che cosa arriva ai programmi (21 dicembre 2026).**

| Percorso | Vulkan Video | D3D11/D3D12 video | NVENC/NVDEC (SDK) | Media Foundation |
|---|---|---|---|---|
| Wine ARM64 | H.264, AV1, VP9 in decodifica, H.264 e AV1 in codifica. H.265 resta nascosto da `winevulkan` di Wine 12.0-rc1 (`UNSUPPORTED_EXTENSIONS`, conversione di `StdVideoH265HrdParameters`) | No: DXVK 3.2.1 ha solo stub del decodificatore, vkd3d-proton 3.2 non ha `ID3D12Video*` | No: Wine non ha `nvencodeapi`/`nvcuvid`. `libnvidia-encode` e `libnvcuvid` entrano nel profilo e servono per ora solo ai programmi macOS (sotto) | Nessun codec (Wine senza GStreamer né FFmpeg) |
| Wine Linux x64 | No: il ponte Vulkan di Ready ha una sola famiglia di code e nessun comando video ([ReadyVkCommands.h](../Engine/LinuxWine/vulkan/ReadyVkCommands.h)) | No, come sopra | No | Nessun codec |

VA-API non è una colonna: nessun percorso Wine lo usa (i programmi Windows non lo conoscono). Serve ai programmi macOS su una scheda AMD, sotto.

**NVENC e NVDEC per i programmi macOS.** `libnvidia-encode.so.1` (NVENC) e `libnvcuvid.so.1` (NVDEC e parser) del driver 620.85.02 entrano nel profilo ([source.json](../Engine/NVIDIA/source.json)). Il loader ELF le carica dopo `libcuda`, solo se ci sono e solo se c'è `libcuda`: lavorano su contesti CUDA e trovano `libcuda` con `dlopen("libcuda.so.1")` e `dlsym`, come il driver Vulkan. Non importano simboli di altre librerie NVIDIA. Dei loro import (30 per `libnvidia-encode`, 115 per `libnvcuvid`, di cui 4 deboli lasciati a NULL come su glibc) mancavano solo `getpriority`, che risponde 0 perché `setpriority` non cambia nulla, e `wcstombs`, preso da macOS. Il caricamento conta gli stub nuovi (`READY_ELF nvcodec cuvid=1 encode=1 stubs=0`). `libnvcuvid` può aprire anche `libEGL.so.1` e `libGL.so.1` per l'interoperabilità con OpenGL: il loader risponde che non ci sono. Il flusso ottico (`libnvidia-opticalflow`) resta fuori, perché l'owner ne rifiuta il motore.

Un programma macOS prende le funzioni da `ready_linux_nvcodec_symbol_v1` della libreria del backend (`ReadyGPUClient.dylib` in un client, `ReadyGPU.dylib` in process); [ReadyNvCodec.h](../Engine/Host/DirectVulkan/ReadyNvCodec.h) lo descrive. Nel client `ready_linux_nvcodec_open_v1` apre ammissione e driver senza Vulkan, come `ready_linux_cuda_open_v1`. Con una scheda AMD, senza le librerie o prima che il driver sia aperto la risposta è NULL. Il programma è collegato come per macOS 11, come ogni client del driver Linux. Le dichiarazioni delle API vengono dagli nv-codec-headers di FFmpeg (MIT), che Ready non copia.

Prova offline: [nvcodec_probe.c](../Engine/Backend/tests/nvcodec_probe.c) nel gate, su un ga102 simulato, prima un client e poi due insieme. Con `--nv-codec-lib` (una cartella del driver con le due librerie) e `--nv-codec-headers` (l'archivio n13.0.19.0, verificato con sha256): nessuno stub; le 2 funzioni NVENC e le 18 NVDEC cercate arrivano dal resolver; `NvEncodeAPIGetMaxSupportedVersion` risponde 13.1; `NvEncodeAPICreateInstance` con la tabella 13.0 la riempie (43 funzioni); il parser H.264 legge un fotogramma I_PCM 176x144 costruito dal test e chiama sequenza, decodifica e visualizzazione una volta ciascuna. `cuvidGetDecoderCaps` apre a ogni chiamata un client RM suo, con device e subdevice. Prima di questo lavoro rispondeva 100 (`CUDA_ERROR_NO_DEVICE`): l'owner rifiutava la lista delle classi nella forma vecchia, `NV0080_CTRL_CMD_GPU_GET_CLASSLIST` (0x800201), e libnvcuvid si fermava lì. I sette controlli che compaiono solo con NVDEC, in ordine di chiamata:

| Controllo | Che cos'è (RM 620.85.02) | Esito |
|---|---|---|
| 0x20808165, 0x20809009, 0x20809001, 0x2080a028 | categorie legacy di GPU, CLK e PERF; non sono nella tabella dei controlli del modulo (`g_subdevice_nvoc.c`): RM li passa al firmware | allora il client rispondeva da sé `NV_ERR_NOT_SUPPORTED` e libnvcuvid proseguiva. Era una risposta inventata: ora l'owner li inoltra tutti e quattro, vedi [Comandi che RM non conosce](#cuda-su-ogni-scheda-nvidia) |
| 0x20800406 `TIMER_GET_GPU_CPU_TIME_CORRELATION_INFO` | `NON_PRIVILEGED`, `API_LOCK_READONLY`, 264 byte: in ingresso l'orologio e il numero di campioni, in uscita coppie di tempi GPU e CPU del proprio subdevice | ammesso; l'owner passa a RM solo i due ingressi e ne fa gli stessi controlli (al più 16 campioni, sorgente 1–4, processore CPU o GSP). Prima era rifiutato e libnvcuvid proseguiva lo stesso |
| 0x800201 `GPU_GET_CLASSLIST` | `NON_PRIVILEGED`, `NO_GPUS_ACCESS`; conteggio e puntatore al buffer del chiamante; la stessa lista della forma V2 già ammessa | ammesso come le altre liste legacy: prima il solo conteggio, poi al più 200 classi; il puntatore non lascia il client, sul filo va solo l'array. Era la causa del 100 |
| 533 = 0x215 `NV0000_CTRL_CMD_GPU_ATTACH_IDS` | `NON_PRIVILEGED`, ma collega GPU al sistema; la tabella di RM vuole 132 byte e libnvcuvid ne manda 128 | con 128 byte RM risponde `NV_ERR_INVALID_ARGUMENT` prima di ogni altra cosa, e il client dà quella risposta (`RK_RM_WRONG_SIZE`); con 132 è ammesso per la sola scheda del client |

Ora libnvcuvid va oltre: oggetto di calcolo confidenziale (`CB33`) e la sua lettura, pagina USERMODE, 160 KiB di memoria di sistema mappata nel proprio spazio GPU (`RM_MAP_MEMORY_DMA`, già ammesso; il simulatore ora lo implementa), 2 MiB di VRAM. Poi duplica (`RM_DUP_OBJECT`) quella VRAM tra due radici RM dello stesso processo, su device con spazi GPU diversi (domini). L'owner lo rifiutava (`EACCES`, regola dei domini in `duplicate_object`) e `cuvidGetDecoderCaps` rispondeva 2 (`CUDA_ERROR_OUT_OF_MEMORY`).

**Duplicazione tra spazi dello stesso client (21 dicembre 2026).** La memoria propria del client (VRAM, pagine, memoria di sistema) può ora servire anche un device di un altro dei suoi spazi GPU. Le radici di partenza e di arrivo si cercano solo nelle tabelle del client (`own_root`), come RM permette tra i client RM di un solo processo Linux: nessun altro processo ne vede niente. Il tipo dell'oggetto, e con lui la sola lettura e la custodia delle viste, passa invariato alla copia, che prende il dominio del device di arrivo. La memoria prestata da un altro processo (`RK_LENT_OBJECT`) e gli intervalli virtuali restano nel proprio dominio; gli spazi di indirizzi seguono, come prima, RM. Con questo libnvcuvid chiede anche `NV0080_CTRL_CMD_GR_GET_CAPS_V2` (ammesso: la tabella già ammessa sul subdevice, record a zero), poi `NVDEC_GET_CAPS_V2` e `NVENC_GET_CAPS`, e risponde 0 con `bIsSupported=1`, un NVDEC, massimo 4096x4096 per H.264 e 8192x8192 per HEVC e AV1, sulle risposte a zero del simulatore (il gate ora lo richiede). Il simulatore annuncia un NVDEC e un NVENC nella lista dei motori. Gli oggetti di ogni client sono tutti liberati. Senza le librerie (la build del motore di oggi) il gate verifica che il resolver non dia nulla. Sulla scheda restano da vedere: le capacità vere, una sessione NVENC (`nvEncOpenEncodeSessionEx`) e un decoder (`cuvidCreateDecoder`) che creano i motori ammessi sopra.

**Il decoder NVDEC (21 dicembre 2026).** Sulla RTX 2080 Ti (`gate-final7`, modulo aperto) `cuvidCreateDecoder` si fermava su 384 KiB di memoria di sistema con vista per la CPU (`RK_NV_SYSTEM kind=62 flags=8208 bytes=393216 … admitted=0`). La simulazione ora segue lo stesso ordine con la sonda in modalità scheda ([nvcodec_hardware.inc](../Engine/Backend/tests/nvcodec_hardware.inc)) e l'owner del ramo. Le richieste incontrate e le decisioni:

| Richiesta di libnvcuvid | Decisione | Perché |
|---|---|---|
| NVOS02 di sistema con vista (`MAPPING_DEFAULT`), 176 byte e poi 384 KiB | ammessa fino a 8 MiB (`RK_SYSMEM_VIEW_MOST`); senza vista resta il limite di una pagina da 64 KiB | Con i pool di RM spenti (`NVreg_EnableSystemMemoryPools=0`) ogni allocazione ha pagine sue. `lend_run` presta la vista solo se ogni pagina da 64 KiB viene dalla riserva esportabile e se il totale è quello chiesto; altrimenti la rifiuta. 8 MiB sono 128 pagine, quindi entrano nei 160 pezzi di un prestito anche sparse (asserzione statica in `NVRegisters.inc`). `charge()` conta le pagine e la vista si revoca come le altre. RM su Linux mappa la stessa memoria di qualunque misura nel file del processo |
| Contesto DMA (`NV01_CONTEXT_DMA`) sulla memoria propria | già instradato dal lead a `RK_NV_CONTEXT` (controlli di `make_context`) | il simulatore ora risponde a NVOS39 come RM |
| 512 byte di VRAM e poi una loro vista per la CPU (`RK_NV_MAPPED bytes=512`) | ogni buffer in VRAM ha pagine intere da 64 KiB (`allocate_heap`); la vista si arrotonda a 64 KiB (`lend_window`) | Una vista è fatta di pagine intere del BAR e RM non mappa più di quanto il buffer contenga (con un buffer più piccolo rifiuta). Con il buffer arrotondato all'allocazione, la vista arrotondata mostra solo quel buffer. Prima `lend_window` rifiutava ogni lunghezza non multipla di 64 KiB. RM arrotonda già alle sue pagine; su Linux mapperebbe 4 KiB |
| Canale `TURING_CHANNEL_GPFIFO_A`, oggetto NVDEC `C4B0`, mappe `RM_MAP_MEMORY_DMA`, controlli del canale, `PERF_BOOST` | già ammessi | nessun rifiuto in simulazione |

Il simulatore ora risponde anche a NVOS02 (pagine proprie e vista nel file dato), a NVOS39 e alle mappe DMA dentro un intervallo virtuale riservato. Esegue inoltre i canali che UVM non conosce attraverso quelle mappe. Esito simulato su un tu102: sessione NVENC rifiutata con 21, come sulla scheda (manca la contabilità delle sessioni di RM aperto); `cuvidCreateDecoder` risponde 0; una figura I_PCM passa per decodifica e visualizzazione, nessun errore di memoria, 489 oggetti liberati su 489. Il simulatore non esegue NVDEC: il canale chiede la fine del lavoro con un semaforo `TRAP` (metodo 0x304, interrupt non bloccante che RM consegna come evento), e quell'evento non arriva. Per questo la modalità simulata confronta zero pixel, non distrugge il decoder e lascia tutto all'owner alla fine del processo. Il gate lo richiede (`ok NVENC/NVDEC card mode on a made-up tu102`). Differenze dal log della scheda che restano nel simulatore: l'`attr` dell'intervallo virtuale da 384 KiB (0x16000000 sulla scheda, 0 qui) e, fino al 21 dicembre 2026, la liberazione di un handle mai creato, che il client respingeva con `EBADF`: ora riceve `NV_OK` come da RM (vedi [Comandi che RM non conosce](#cuda-su-ogni-scheda-nvidia)).

**Due file di render per un client AMD.** RADV e il driver VA aprono ognuno il proprio file sul nodo di render, quindi ognuno ha la propria VM GPU. Le attese armate (`RK_AMD_ARM`) ricordano ora il file che ha creato i loro syncobj temporanei e li distruggono lì, se è ancora aperto; prima si usava il file della richiesta o, a fine sessione, l'ultimo trovato.

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --nv-archive "$NVIDIA_SOURCE" \
    --nv-codec-lib "$NVIDIA_LIB" --nv-codec-headers nv-codec-headers-n13.0.19.0.tar.gz
```

L'esito atteso contiene `ok NVENC/NVDEC libraries in isolated clients on a made-up ga102`; senza i due argomenti `ok no NVENC/NVDEC libraries beside the ICD`.

**VA-API per i programmi macOS (AMD).** È la strada verso il codificatore VCE di Polaris e Vega, che RADV non guida, e verso UVD e VCN anche fuori da Vulkan. [build-linux.sh](../Engine/RADV/build-linux.sh) compila, dopo RADV e senza toccarlo, libva 2.24.1 (`libva.so.2`, `libva-drm.so.2`, solo DRM) e il driver VA di radeonsi di Mesa 26.3.1 con gli stessi codec: un'immagine sola, `libgallium_drv_video.so`, che libva apre come `radeonsi_drv_video.so`. Niente OpenGL, EGL né LLVM: senza EGL e GLX Mesa costruisce il driver VA da solo. Dipende solo da `libc`, `libm` e `ld-linux`; libdrm, libelf, libzstd e zlib sono dentro. Due correzioni della build, solo per il VA: in libdrm_amdgpu `handle_table_*` cambia nome (con entrambe statiche collide con la tabella di Mesa) e `elf_error.o` di `libelf.a` di Debian, scritto con TLS local-exec che in una libreria condivisa punta fuori, è ricompilato `-fPIC` da [libelf-error-pic.py](../Engine/RADV/libelf-error-pic.py), con le stesse funzioni e gli stessi messaggi. Il loader ELF carica le tre immagini da `va/` accanto a `libvulkan_radeon.so`, prima di RADV e solo se ci sono (`READY_ELF va libva=1 drm=1 driver=1 stubs=0`); senza `va/` tutto resta com'era. Il `dlopen` del driver da parte di libva è ammesso solo dopo il caricamento. Dei loro import mancavano `strtod_l` e `strtof_l` (presi da macOS), `newlocale` e `freelocale` fuori dal laboratorio (gli stessi di `__newlocale`/`__freelocale`) e `sync` (non fa nulla).

Il programma prende le funzioni di libva da `ready_linux_va_symbol_v1`; [ReadyVaApi.h](../Engine/Host/DirectVulkan/ReadyVaApi.h) lo descrive. `vaGetDisplayDRM` vuole un descrittore Linux del nodo di render, che il codice macOS non può aprire: `ready_linux_va_display_v1` ne apre uno suo e dà il `VADisplay`; `ready_linux_va_display_close_v1` lo chiude dopo `vaTerminate`. Il file è un secondo, non quello di RADV: RADV e il driver VA hanno ciascuno la propria libdrm_amdgpu e quindi il proprio allocatore di indirizzi GPU, e due allocatori sullo stesso file (una sola VM) darebbero gli stessi indirizzi. Nell'owner un'apertura del nodo di render di un client AMD crea ogni volta un file Linux nuovo, quindi una VM nuova; le richieste tipizzate portano il file a cui vanno, le viste CPU sono per file e la riserva di memoria è quella del client per tutti e due. Nel client `ready_linux_va_open_v1` apre ammissione e driver senza Vulkan, solo con una scheda 0x1002. Con NVIDIA, senza le librerie o prima del driver la risposta è NULL. I fotogrammi passano a RADV e da RADV come dma-buf (PRIME, già nella lista chiusa). Nessuna richiesta del percorso VA su Polaris e Vega è fuori dalla lista chiusa dell'owner: `DRM_AMDGPU_VM`, `GEM_USERPTR`, le code utente, FLINK, `GET_CLIENT` e l'autenticazione restano fuori, ma il VA le chiede solo con opzioni di debug, su GFX11+ o su un nodo primario.

Prova offline senza scheda né owner: [va_probe.c](../Engine/Backend/tests/va_probe.c), collegato con i sorgenti del client, carica RADV da un profilo AMD privato con `va/` accanto. Le tre immagini si caricano senza stub, gli inizializzatori girano, 21 funzioni (tra cui `__vaDriverInit_1_24`, `vaInitialize`, `vaGetDisplayDRM`) arrivano dal resolver e nessuna di RADV; senza owner il nodo di render non si apre e non resta nulla. Con le intestazioni di libva (dall'archivio fissato, sha256) `vaInitialize` gira su un display fatto con i costruttori di libva che nomina radeonsi e non ha file DRM: libva apre il driver con `dlopen`, trova `__vaDriverInit_1_24` e lo chiama, e il driver risponde `VA_STATUS_ERROR_INVALID_PARAMETER` prima di toccare un dispositivo. Lo stesso RADV senza `va/` si carica come prima e il resolver non dà nulla. Nel gate è un passo facoltativo; un `vaInitialize` vero vuole una scheda (l'owner crea i file di render AMD solo se `renderD128` è di 0x1002). Sulla scheda restano da vedere: `vaInitialize` e le capacità (VCE `VAEntrypointEncSlice` per H.264 e HEVC), una codifica VCE e una decodifica UVD/VCN vere, e le richieste eventualmente rifiutate (`RK_AMD_REFUSED`).

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --nv-archive "$NVIDIA_SOURCE" \
    --amd-profile "$AMD_PROFILE" --libva-source libva-2.24.1.tar.gz
```

L'esito atteso contiene `ok VA-API beside RADV through the ELF loader`.

**Vulkan Video per i programmi macOS.** Un programma nativo che usa l'eGPU attraverso Ready riceve dal driver del proprio processo le code e le estensioni video (NVIDIA e RADV), senza altro da caricare. [video_probe.c](../Engine/Backend/tests/video/video_probe.c) le prova: rapporto delle capacità per H.264, H.265, AV1 (decodifica e codifica) e VP9 (decodifica); decodifica H.264 di uno stream con risultato noto al byte (macroblocchi I_PCM e P_Skip, IDR P P IDR P P, generato da [video_gen.c](../Engine/Backend/tests/video/video_gen.c)), in ogni modo di uscita che il driver offre; codifica H.264 IDR+P a QP costante, ridecodificata dalla GPU e controllata con il PSNR. Senza codificatore (Vega, Polaris) passa con la sola decodifica. Offline il programma gira attraverso il vero loader Khronos contro un driver finto ([video_mock_icd.c](../Engine/Backend/tests/video/video_mock_icd.c)), e lo stream di prova si verifica con l'ffmpeg del Mac:

```sh
python3 -B Scripts/test_video.py --work "$WORK_VIDEO" --engine-build "$ENGINE_BUILD"
```

Sulla scheda, dopo la preparazione di `test_nvidia_lkl.py` e con le stesse condizioni di `--cuda`: `python3 -B Scripts/test_video.py --hardware --work "$WORK" --engine-build "$ENGINE_BUILD" --query "$QUERY" --dma-results "$DMA"` (per AMD anche `--vendor amd --profile … --amd-icd …`). Atteso `VIDEO_PROBE … result=pass`.

**Prove (21 dicembre 2026).** Solo offline, nessuna scheda. Il gate NVIDIA con le librerie dei codec, le intestazioni e il profilo AMD con VA passa (40 prove, `gate-final1`): motori video ammessi e rifiutati, letture di libnvcuvid, NVENC (`create_instance=0 api=13.0`, sessione aperta sulla scheda simulata) e NVDEC (parser e `cuvidGetDecoderCaps` per H.264, HEVC e AV1), VA-API accanto a RADV senza simboli mancanti. `test_video.py` passa tutti i controlli offline. Prima della modifica dei domini tre corse su cinque del gate, fatte mentre il Mac compilava altro, si erano fermate nei test del servizio GPU (`service thread`, `RK_NV_FREE_CHILD`/`RK_NV_LEND_REGISTERS` con `EIO`, o `over_lkl`); `test_gpu_service.py` da solo passa 24/24 due volte e quei test non toccano il codice video. Causa trovata il 25 dicembre 2026: il campanello della richiesta precedente ([Richieste tra client e owner](#richieste-tra-client-e-owner)). RADV con i codec è stato compilato senza rete anche fuori dalla VM, con clang e un sysroot Debian 13: stesse rilocazioni e stesso TLS della build con gcc; clang chiama `bcmp`, che il loader ELF prende da macOS come `memcmp`. Sulla scheda restano da vedere: le estensioni e le code annunciate, una decodifica e una codifica vere con ciascuna API, le eventuali richieste ancora rifiutate (`RK_SHAPE_REFUSED`, `RK_RM_QUERY … admitted=0`, `RK_AMD_REFUSED`) e il caricamento del firmware UVD e VCE in LKL.

**Sulla scheda (21 dicembre 2026, RTX 2080 Ti, modulo aperto 620.85.02, ingresso DisplayPort, nessuna immagine sul monitor).** Ogni corsa in background fino al termine, con rilascio completo (`released 1 halt 1`) e `open=0 quarantined=0` dopo ognuna.

| API | Esito |
|---|---|
| Vulkan Video, capacità | Coda di decodifica (famiglia 3) e di codifica (famiglia 4); H.264, H.265 e VP9 in decodifica, H.264 e H.265 in codifica; AV1 assente (la 2080 Ti non lo ha) |
| Vulkan Video, decodifica H.264 | 6 immagini su 6 identiche al byte (`test_video.py --hardware`) |
| NVDEC (libnvcuvid) | `cuvidCreateDecoder` riuscito, 6 immagini su 6 identiche al byte (`test_nvidia_lkl.py --nvcodec`) |
| Vulkan Video, codifica H.264 | 8 immagini IDR+P a QP 24; ridecodificate dalla GPU con PSNR Y minimo 48,56 dB; lo stesso con l'ffmpeg del Mac (`test_video.py --hardware`) |
| NVENC (libnvidia-encode) | Sessione aperta, 8 immagini, 5.248 byte; PSNR Y minimo 46,66 dB con l'ffmpeg del Mac (`test_nvidia_lkl.py --nvcodec`) |

**Le sessioni di codifica: un errore nostro.** Prima di aprire una sessione il driver (Vulkan Video e NVENC allo stesso modo) chiede al proprio subdevice `0x20808165` (1 byte in uscita: «qualunque numero di sessioni?») e, se la risposta è no, prende una sessione con `0x20808163` (4 byte: il tipo, da 0 a 2) e la lascia con `0x20808164`. Nessuno dei tre è negli header pubblici né nelle tabelle dei controlli del modulo aperto, quindi il client rispondeva da sé `NV_ERR_NOT_SUPPORTED` (`RK_RM_UNKNOWN`) e il driver negava la sessione («AuthorizeEncoderSession: Failed», `VK_ERROR_TOO_MANY_OBJECTS`, NVENC 21). La premessa era sbagliata: il firmware GSP ha tabelle proprie, più ampie di quelle del modulo (in `gsp_tu10x.bin` i tre comandi sono elencati per il subdevice come `NON_PRIVILEGED`, con 4, 4 e 1 byte), e il RM della scheda, modulo aperto, ha risposto `NV_OK` a tutti e tre appena l'owner glieli ha inoltrati. Lo stesso valeva già per `0x20808159` di CUDA. Ora l'owner li ammette in forma stretta: solo sul subdevice del client, la domanda in sola uscita, la sessione con il solo tipo da 0 a 2 ([NVUvm.h](../Engine/Backend/SharedLKL/NVUvm.h), `RK_ENCODER_*`). Il limite di sessioni resta quello di RM, che le conta per scheda e le riprende con il subdevice, cioè con il client; l'owner non risponde mai al posto suo.

**Chiuso il 21 dicembre 2026 (solo simulazione).** Le quattro letture che il client dichiarava ancora «non supportate» da sé (`0x20809001`, `0x20809009`, `0x2080A028`, `0x2080A006`) e i comandi sull'oggetto `NV2081_BINAPI` (`0x20810107`, `0x20810108`, `0x20810109`) ora arrivano al firmware in forma tipizzata; `0x2080A006` si è rivelato un ordine di due parole, non una lettura. Il meccanismo di RM, la tabella dei comandi e ciò che resta rifiutato sono in [Comandi che RM non conosce](#cuda-su-ogni-scheda-nvidia). Il gate fallisce se in una corsa simulata compare `RK_RM_UNKNOWN`, `RK_RM_BINAPI`, un rilascio rifiutato o un `RK_RM_QUERY … admitted=0` diverso da `GPU_ATTACH_IDS` a 128 byte. Sulla scheda resta da vedere che cosa risponde il firmware e che cosa i driver chiedono dopo: con una risposta vera a `0x20809009` e a `0x2080A028` libnvcuvid e libcuda possono fare domande che finora saltavano.

Lungo la strada di libnvcuvid sono emerse sulla scheda, nell'ordine: la tabella dei controlli che RM converte (`rmDeprecatedControlTable`, ora letta da `rm_exports.py`, quindi `BUS_GET_INFO` non è più dato per sconosciuto ed è ammesso come `BUS_GET_INFO_V2`), `GPU_ATTACH_IDS` con una misura che RM rifiuta (stato di RM dato dal client), memoria di sistema sotto la pagina e con vista fino a 8 MiB, un context DMA creato con l'allocazione generica (stessa richiesta e stessi controlli di `ALLOC_CONTEXT_DMA2`), una vista di 512 byte di VRAM (ogni buffer in VRAM ha ora pagine intere da 64 KiB, la vista si arrotonda e resta sotto 256 MiB). La scheda AMD (Vega) era spenta o scollegata: RADV con il video e VA-API restano da provare.

**Pagine web.** Il percorso del browser sul monitor esterno è descritto in [WEB_APPS.md](WEB_APPS.md).

## Tabella delle evidenze

| Fase | NVIDIA, client nativo | NVIDIA, Wine ARM64 + FEX | NVIDIA, Wine x86-64 + FEX + LKD | AMD, tutti i profili |
|---|---|---|---|---|
| Acquisizione unica e rilascio confermato | Hardware | Hardware | Hardware | Hardware, Vega 64 |
| Identità del client, nonce, utente senza privilegi | Hardware | Hardware | Hardware | Hardware, Vega 64 |
| Viste di registri, memoria di sistema e VRAM | Hardware | Hardware | Hardware | Hardware: memoria di sistema; nessuna vista di registri o VRAM, per scelta |
| `VkDevice` e canali propri | Hardware | Hardware | Hardware | Hardware, Vega 64 |
| Riempimento, copia, fence, confronto byte per byte | Hardware | Hardware | Aperto | Aperto |
| Due client insieme, 120 frame ciascuno | Hardware | Hardware | Aperto | Aperto |
| Uscita normale di A, B continua, A riparte | Hardware | Hardware | Aperto | Aperto |
| Conteggio delle BAR dopo le uscite | Hardware | Hardware | Hardware | Aperto |
| CUDA: contesto, copie, stream, un kernel | Hardware | Aperto | Aperto | Non applicabile |
| CUDA: due processi insieme, ognuno col proprio driver | Hardware | Aperto | Aperto | Non applicabile |
| CUDA su Ampere e Ada | Simulazione, vera libcuda | Aperto | Aperto | Non applicabile |
| DLSS e ray tracing in un gioco cliente dell'owner | Non applicabile | Hardware | Aperto | Non applicabile |
| DLSS con un driver per processo (gioco che apre il proprio driver) | Non applicabile | Hardware | Aperto | Non applicabile |
| CUDA di un processo Linux x86-64 della famiglia | Non applicabile | Non applicabile | Simulazione | Non applicabile |
| Uscita forzata e alias ostile | Simulazione | Aperto | Aperto | Simulazione, codice comune |
| Revoca della RAM a client vivo, riuso di un blocco | Simulazione | Aperto | Aperto | Simulazione, kernel comune |
| Gioco Direct3D 12 completo, immagine nella finestra del Mac | Non applicabile | Hardware | Aperto | Hardware, Vega 64 |
| Gioco Direct3D 11 con EAC, menu principale nella finestra del Mac | Non applicabile | Aperto | Hardware | Hardware, Vega 64 |
| Gioco sul monitor della scheda, Wine in un processo proprio senza owner | Non applicabile | Hardware | Hardware | Non applicabile: il gioco è cliente dell'owner |
| Libreria sul monitor, gioco, ritorno della libreria nello stesso avvio di Ready | Non applicabile | Hardware | Hardware | Hardware, Vega 64 |
| Libreria Qt con `VkDevice` proprio | Hardware | Aperto | Aperto | Aperto |
| Libreria viva durante il gioco, scanout diretto e ritorno, stesso owner | Non applicabile | Hardware | Hardware | Hardware, Vega 64 |
| Menu della libreria sopra le immagini vive di un gioco | Simulazione, monitor simulato | Hardware | Hardware | Hardware, Vega 64 |
| Flip su monitor fisico da un client | Hardware | Aperto | Aperto | Hardware, Vega 64 |
| Servizio: un gioco entra ed esce, la libreria continua | Simulazione | Hardware | Hardware | Hardware, Vega 64 |
| Servizio: un programma ucciso o bloccato, gli altri continuano | Simulazione | Aperto | Aperto | Aperto |
| Servizio: finestre BAR1 restituite con altri client vivi | Simulazione, RM simulato | Hardware | Hardware | Aperto |

### Misure dell'ultima prova fisica

RTX 2080 Ti `10de:1e07`, driver 620.85.02, pagine host da 16 KiB, nessun monitor.

| Grandezza | Valore |
|---|---|
| Processi client, uno dei quali riavviato | 3 |
| Copie da 64 KiB verificate per client | 32, per 2 MiB |
| Frame di triangoli, pixel verificati | 600, per 2.457.600, nessun errore |
| Sovrapposizione reale di due client | 38,4 ms e 38,8 ms, su circa 39 ms per 120 frame |
| 120 frame di B da solo | 16,3 ms |
| Richieste all'owner durante i 120 frame | 0 in quattro fasi su cinque, 4 nella restante |
| Richieste totali per client, avvio e chiusura compresi | da 1.548 a 1.550 |
| Canali, mappature GPU, viste di memoria per client | 9, 87, 51 |
| Riferimenti alla BAR0: base e dopo le uscite | 7 e 7 |
| Riferimenti esterni alla BAR1: base e dopo le uscite | 4 e 4 |
| Picco DMA | 228.327.424 byte (217,7 MiB) |
| Margine minimo sotto il tetto di 384 MiB, riserva esclusa | 161.742.848 byte (154,2 MiB) |
| Copie GPU dell'owner prima e dopo i client | 256 byte ciascuna, corrette |
| Invii GPU dei client | 152 per i due client brevi, 392 per quello continuo |
| Rilascio | `openpci_released=1`, bus mastering spento, LKL arrestato, `open=0 quarantined=0` |

Una prova intermedia si è chiusa con un errore di memoria dell'owner durante l'avvio, prima di usare la GPU: il codice chiamava per errore lo `snprintf` del kernel. La DEXT ha recuperato la scheda senza quarantena. Un controllo offline ora lo impedisce.

I tempi comprendono registrazione, invio, attesa e verifica dei pixel: non sono una misura di prestazioni. Costi CPU e GPU dei client e consumo reale del DART non sono stati misurati.

### Giochi con il percorso predefinito

App completa, RTX 2080 Ti, una corsa per riga, 17 dicembre 2026. Alla fine la scheda è sempre tornata libera, senza quarantena.

| Gioco | Immagine | Media fps | 1% più lento | Core CPU | Picco DMA |
|---|---|---|---|---|---|
| Rocket League, menu, 1440p, limite 360, Wine x86-64 | Finestra del Mac | 296,2 | 198,4 | 2,05 | 467.894.272 byte |
| Rocket League, stesso menu | Monitor a 119,88 Hz | 119,88 | 105,1 | 1,01 | 402.472.960 byte |
| Cyberpunk 2077, benchmark 1440p Ultra, Wine ARM64 | Finestra del Mac | 42,1 | 25,2 | 5,44 | 1.143.242.752 byte |
| Cyberpunk 2077, stesso benchmark | Monitor a 119,88 Hz | 43,9 | 20,7 | 3,74 | non registrato |

Sul monitor la frequenza non supera quella dello schermo. Una corsa sola non basta a confrontare il punto 1% tra le righe.

### Libreria e gioco insieme

App completa, RTX 2080 Ti, monitor DisplayPort a 3840×2160 e 119,88 Hz, un solo owner, 17 dicembre 2026. Una corsa per riga. Il menu si apre due volte durante ogni corsa.

| Gioco | Media fps | Percorso dell'immagine | Menu: prima e seconda apertura |
|---|---|---|---|
| Cyberpunk 2077, 1440p Ultra, Wine ARM64 | 43,7 | Diretta, 0 copie | 112 e 12 ms |
| Cyberpunk 2077, DLSS Prestazioni e ray tracing, Wine ARM64 | 39,1 | Diretta, 0 copie | 140 e 8 ms |
| Rocket League, menu, 1440p ingrandito a 4K, Wine x86-64 | 133,2 | Diretta, 0 copie | 26 e 17 ms |

La riga di Rocket League è precedente alla correzione del ritmo descritta sotto.

- Per restituire finestre di memoria, i client vivi sono stati fermati per 382 µs al massimo.
- La libreria importa le immagini del gioco dal file esportato dall'owner. Quello del driver del gioco viene rifiutato (`form=0`, -95) e non serve.
- In ogni corsa: `openpci_released=1`, bus mastering spento, LKL arrestato, `open=0 quarantined=0`.

**Un blocco che non era della scheda.** Alla prima apertura del menu Cyberpunk si fermava per 1.022 ms. Il gioco chiede lo stato del cursore dal proprio thread di disegno, e la risposta aspettava il thread principale di Ready, occupato a preparare la pagina. Ora [ReadyHostedView.m](../Sources/ReadyHostedView/ReadyHostedView.m) aspetta al massimo 4 ms, poi risponde dall'ultimo stato noto. Il thread principale applica la stessa richiesta dopo, nello stesso ordine. Con il menu aperto il fotogramma più lungo è sceso a 133 ms.

### Rocket League oltre la frequenza del monitor

Menu principale, VSync spento, limite del gioco a 360, RTX 2080 Ti, monitor a 119,88 Hz, 17 dicembre 2026. Una corsa per riga, 60 secondi a partire da 20 secondi dopo il primo frame.

| Dimensione e percorso | Media fps | Mediana | 99° percentile | 1% più lento |
|---|---|---|---|---|
| 2560×1440, client dell'owner condiviso | 333,3 | 3,00 ms | 3,27 ms | 280,0 |
| 3840×2160, client dell'owner condiviso | 205,2 | 4,88 ms | 5,08 ms | 195,1 |
| 3840×2160, il gioco possiede la scheda, flip immediati | 201,1 | 4,97 ms | 5,12 ms | 184,3 |
| 3840×2160, client dell'owner condiviso, Mailbox, qualità ridotta | 359,7 | 2,78 ms | 3,05 ms | 309,8 |

Nell'ultima riga sono spenti ombre dinamiche, occlusione ambientale, bloom, profondità di campo, sfocatura di movimento e materiali di alta qualità, e le texture sono ridotte. Il gioco è al proprio limite di 360: 38.597 immagini presentate, 13.113 flip, nessuna copia.

Prima della correzione il gioco aspettava il monitor: le immagini già finite contavano come frame in volo. Ora contano solo quelle che il gioco o la GPU stanno ancora usando.

**Perché non 359,77 fps in 4K, come il 14 dicembre.** La [vecchia misura](../Engine/LinuxWine/README.md) ha la stessa scheda, le stesse impostazioni grafiche, e DXVK, driver e firmware identici byte per byte. La scena però è un'altra. Il 14 dicembre il gioco era alla build `261031.63733.533021`. Oggi è alla `261208.8323.537086`, quella della stagione 25.

| | 14 dicembre | 17 dicembre |
|---|---|---|
| Chiamate di disegno per frame, media della sessione | 143 | 403 |
| Frequenza e potenza della GPU | 1905 MHz, circa 245 W | da 1875 a 1905 MHz, da 238 a 255 W |
| Carico della GPU letto da NVML | Da 93 a 94% | 99% |

In 4K il limite è quindi la GPU, e il percorso condiviso non costa più di quello con la scheda in esclusiva. Già il 14 dicembre, con 213 chiamate per frame, la stessa app in sviluppo dava circa 150 fps. Non è stato provato il vecchio motore con la build attuale del gioco: il confronto diretto tra i due motori in 4K manca.

## Richieste tra client e owner

Il client e il suo task nell'owner si scambiano una richiesta alla volta in una pagina che solo loro mappano. Chi aspetta guarda la pagina per un tempo breve (50 microsecondi l'owner, 30 il client), poi dorme sul socket autenticato. Il socket porta solo il risveglio e segnala subito la fine dell'altro processo. L'owner copia ogni richiesta una volta sola prima di controllarla.

Tempi di una chiamata su sola CPU, messaggi da 104 byte, mediane:

| Trasporto | Senza pause | Pausa di 50 microsecondi |
|---|---|---|
| Socket | 4,5 µs | 3,0 µs |
| Messaggi Mach | 2,1 µs | 2,4 µs |
| Memoria condivisa, attesa attiva di 50 µs | 0,1 µs | 0,1 µs |

Mach dimezza circa il costo del socket, ma ogni richiesta passa comunque dal kernel di macOS e dallo scheduler. Una `fcntl` di Linux completa dal client è scesa da circa 9 a 0,17 microsecondi. Nell'owner costa 0,04.

**Campanello in ritardo (corretto il 25 dicembre 2026).** Chi scrive pubblica prima il numero, poi guarda se l'altro dorme e solo allora suona il campanello. Se il Mac ferma il suo thread tra le due cose per più di 30–50 µs, l'altro ha già visto il numero, fatto la sua parte ed è tornato a dormire per il numero dopo: il campanello suona allora per quello sbagliato. Prima l'anello lo prendeva per un errore e chiudeva la connessione. Il programma perdeva la scheda, su AMD e NVIDIA, e la richiesta in corso tornava `EIO`. Succedeva solo con i core del Mac occupati, ed è la causa dei guasti saltuari dei test del servizio. Ora chi aspetta rialza la bandiera e continua. [ring_test.c](../Engine/Backend/tests/ring_test.c) rallenta apposta chi scrive: il codice di prima si ferma al secondo numero. Nello stesso giorno il primo prestito di registri e di finestre conta i riferimenti senza che altre viste possano nascere o finire nel frattempo.

## Il monitor della scheda

Il monitor resta dell'owner: file DRM, modo, flip. Un client lo usa con poche richieste tipizzate e una pagina di stato in sola lettura. La libreria disegna con il proprio ICD e il proprio `VkDevice` ([ReadyLibraryVulkan.cpp](../Engine/Host/DisplayLibrary/ReadyLibraryVulkan.cpp)). Nessun comando Vulkan passa dall'owner e nessun pixel viene copiato.

| Richiesta | Contenuto |
|---|---|
| `RK_SCANOUT_OPEN` | Modo, formato e modificatori ammessi. La prima volta presta la pagina di stato |
| `RK_SCANOUT_ADD` | Nome di un proprio oggetto in VRAM, scostamento, passo e modificatore dell'immagine. Al massimo quattro |
| `RK_SCANOUT_SHOW` | Numero di una propria immagine già finita dalla GPU |
| `RK_SCANOUT_END` | Rinuncia al monitor. L'uscita del processo vale lo stesso |
| `RK_SCANOUT_COMPOSE` | Solo libreria. Mette o toglie la libreria tra il gioco e il monitor |
| `RK_SCANOUT_TAKE` | Solo libreria. Prende l'immagine più recente del gioco e restituisce la precedente |
| `RK_SCANOUT_LEND`, `RK_LENT_INFO`, `RK_LENT_IMPORT` | Libreria: prestito di un'immagine del gioco e sua importazione. Registratore: lo stesso, per un'immagine che è stata sul monitor |
| `RK_SCANOUT_CONFIGURE` | Solo libreria. Altra modalità o altra uscita |
| `RK_SCANOUT_WATCH` | Solo registratore. L'immagine che è sul piano: nome, programma, numero e ora del flip. Rende la precedente |
| `RK_SCANOUT_RELEASE` | Solo registratore. Rende l'immagine; `-116` se il programma l'ha già riavuta e quindi la copia va scartata |

Il registratore è un terzo ruolo di `--join` (`recorder`): un solo client, senza immagini proprie, che legge quella sul piano di chiunque sia. Il flip e i programmi non lo aspettano mai. Vedi [RECORDING.md](RECORDING.md#external-card).

**Come un'immagine arriva al monitor.** Il client crea un'immagine Vulkan con un modificatore DRM comune al piano e al driver, o lineare se il driver non offre l'estensione. Vulkan non dice quale oggetto RM c'è dietro una `VkDeviceMemory`: il filtro del client annota quello che il suo ICD alloca durante quella sola chiamata. L'owner cerca il nome nella radice del client, confronta l'immagine, righe di riempimento comprese, con la dimensione che ha registrato lui all'allocazione, e fa esportare a RM quell'oggetto su un file nuovo del task del client. Il thread del monitor prende il file, lo importa in `nvidia-drm` e crea il framebuffer. NVKMS conserva un proprio riferimento: la fine del client non toglie memoria al monitor.

**Memoria delle immagini sul monitor NVIDIA.** Per una superficie dedicata al piano di scansione, il client chiede a RM un'allocazione fisicamente contigua in VRAM. Controlla la risposta prima di offrire l'immagine al monitor. L'importazione riuscita del framebuffer non è una prova della disposizione fisica. Il controllo si applica al buffer della libreria e a quelli del gioco che possono andare sul piano. Le riserve virtuali, le pagine di sistema, le immagini delle pagine web e RADV conservano la collocazione precedente. Se l'allocazione non è idonea, il client prova gli altri formati di memoria ammessi dal monitor. Il test CPU `Engine/Backend/tests/nv_control_test.c` verifica il caso 3840×2160 con passo di 15.360 byte e 2.304 righe compresa l'altezza di riempimento.

**Isolamento.** Il client non riceve framebuffer, descrittori, nodi DRM o indirizzi. Un nome altrui non esiste nelle sue radici. Compressione e modificatori di altri produttori sono rifiutati. Non è stato aggiunto alcun inoltro di ioctl.

**Fence.** Qt chiude un frame fuori schermo aspettando la propria `VkFence`. `SHOW` arriva quindi a lavoro finito e il flip parte senza fence in ingresso. Un client che mentisse rovinerebbe solo la propria immagine.

**Ritmo.** Tre immagini: una sul monitor, una in attesa del flip, una da disegnare. Il client disegna il frame successivo quando il flip precedente è finito. Una pagina ferma non produce frame, flip o richieste.

**Passaggio di mano.** Vince il programma di rango più alto che ha un'immagine: il gioco sulla libreria. L'ultima immagine della libreria resta intatta e torna al primo flip dopo l'uscita del gioco. Se un flip fallisce o il monitor sparisce, l'epoca cambia: le immagini vecchie non valgono più e ogni client ne crea di nuove al ritorno.

**Impostazioni.** Senza una modalità scelta, l'uscita usa la risoluzione nativa del monitor, cioè quella della prima modalità elencata da DRM, alla frequenza più alta disponibile. Se la modalità scelta manca, usa la frequenza più alta alla stessa risoluzione: alcuni monitor elencano i 144 Hz solo dopo la prima immagine, e un gioco che parte in quel momento deve già vedere la risoluzione giusta. L'owner scrive nella pagina di stato anche le modalità, le uscite e le misure in millimetri dell'EDID del monitor. La libreria le passa alla pagina «Schermo» di Ready, che ne ricava la [dimensione dell'interfaccia](INTERFACE_SCALE.md). Cambiare solo quella non interrompe nulla. Un'altra modalità o un'altra uscita non cambia owner né processi: la libreria la chiede, l'owner la imposta, l'epoca cambia e ogni programma crea nuove immagini. Se il monitor non la offre, l'owner rifiuta e non cambia nulla. Se il driver fallisce durante il cambio, torna la modalità precedente. Simulazione per l'ordine delle operazioni, Sorgenti per il cambio vero in `nvidia-drm`.

**Spegnimento.** L'owner toglie prima l'immagine, con l'uscita ancora attiva, poi spegne l'uscita. Se le due cose avvengono insieme, `nvidia-drm` aspetta per 3 secondi un evento che non arriva (`Flip event timeout`).

**Uscite.** DisplayPort, HDMI e DVI, con il nome che dà loro il kernel (`DP-2`, `HDMI-A-1`, `DVI-D-1`). Senza una scelta nelle impostazioni si usa la prima collegata; DisplayPort viene prima delle altre. L'uscita aperta resta quella finché il monitor non si scollega.

**Segnale HDMI.** Nell'HDMI il kernel non sa se il monitor mostra l'immagine: la modalità riesce anche con il monitor in standby o su un altro ingresso. Sopra i 340 MHz di clock il ricevitore deve inoltre sapere che i dati sono codificati (scrambling), e se si riavvia lo dimentica. Dopo ogni modalità e ogni evento di collegamento l'owner chiede quindi al ricevitore, ogni mezzo secondo e via SCDC, se ha agganciato il segnale; smette quando lo vede per due volte di fila, così durante il gioco non c'è traffico. Se resta nero per 4 secondi imposta di nuovo la modalità, al massimo due volte. Se il monitor dorme lo richiede ogni 2 secondi e non cambia nulla finché non si sveglia. Se non risponde, lo lascia stare. Righe `RK_SCANOUT_RECEIVER` nel registro. Simulazione per il comportamento, Aperto sulla scheda per il recupero.

**Cosa non c'è.** HDR.

### Il menu sopra il gioco

Simulazione per il comportamento, Sorgenti per le chiamate a RM, Aperto sulla scheda.

| Stato | Sul monitor | Libreria | Gioco |
|---|---|---|---|
| Menu chiuso | L'immagine del gioco, senza copie | Non disegna e non manda richieste | Un flip per refresh |
| Menu aperto | L'immagine della libreria, con dentro quella del gioco | Compone a ogni nuova immagine | Un'immagine per refresh, come prima |

**Apertura e chiusura.** `COMPOSE` da solo non cambia nulla: le immagini del gioco restano sul monitor finché la libreria non ha pronta la sua prima, che contiene già quella del gioco. Alla fine della dissolvenza il piano torna al gioco con un solo flip. Nessuna delle due direzioni cambia modo o lascia il piano vuoto. Sfocatura e dissolvenza sono gli stessi shader e lo stesso elemento Qt del percorso in process ([ReadyGameImageItem.h](../Engine/Host/DisplayLibrary/ReadyGameImageItem.h)).

**Chi può scrivere.** Un'immagine del gioco è occupata finché la legge il monitor, finché la libreria l'ha presa o finché è la più recente. La libreria ne tiene una sola alla volta, e la prende solo quando il frame sta per essere registrato. Il gioco ha sempre quattro immagini del monitor, anche se ne chiede tre. In FIFO ne usa quante ne ha chieste, quindi la coda non si allunga: quella in più serve mentre solo la libreria ne legge una. Così ne resta una libera anche se la libreria si blocca durante l'apertura. Dietro il menu l'owner conta i refresh al posto dei flip, quindi FIFO conserva il ritmo.

**Prova del menu.** Alla prima immagine del gioco la libreria disegna il menu quattro volte in una propria immagine che nessuno vede, a bassa priorità: ogni tipo di elemento, i caratteri e la sfocatura, poi la pagina presente. Usa un'immagine vuota propria, non quelle del gioco. All'apertura non resta quindi nulla da costruire per la prima volta.

**Chi mostra un'immagine non aspetta gli altri.** Il lucchetto del monitor protegge solo gli elenchi. Copiare a un lettore il file di un'immagine (la libreria lo chiede per tutte quelle del gioco quando apre il menu), chiudere i buffer di un programma che esce e scrivere nel registro avvengono senza: prima un gioco che mostrava un'immagine in quel momento restava fermo finché il kernel non rispondeva. Un conteggio dei lettori tiene aperti i file finché la copia è finita. Solo un cambio di modo chiude i vecchi buffer con il lucchetto, e lì l'immagine cambia comunque. `scanout_test.c` lo prova con un kernel che non risponde.

**Attese.** Sopra 50 ms vengono scritte, con un limite di righe: `READY_PORT slow=` nel gioco (nessuna immagine libera, GPU, richiesta `SHOW`, flip precedente, oppure, sopra 40 ms, un frame lungo senza attese del port), `RK_SLOW_REQUEST` e `RK_SCANOUT slow flip` nell'owner, `READY_LIBRARY_MENU` per i tempi di apertura e chiusura, `READY_HOST main thread busy` quando il thread principale di Ready fa aspettare una richiesta della finestra.

**Fine di un programma.** Se la libreria muore con il menu aperto, il piano torna subito al gioco. Se muore il gioco, la libreria lascia la sua immagine e torna alla propria pagina. Con una nuova epoca il menu resta richiesto e i prestiti ricominciano.

**Come la libreria legge le immagini.** Il driver del gioco esporta la memoria dell'immagine con `vkGetMemoryFdKHR`. Il file resta nei task Linux: il gioco ne nomina uno proprio, l'owner controlla che contenga proprio quell'immagine e ne conserva una copia. La libreria riceve un file che serve solo a un'importazione. Il suo driver la chiede con i due comandi previsti da RM, letti dal filtro come richieste tipizzate:

| Comando di RM | Uso |
|---|---|
| `NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECTS_TO_FD` (`0x3d0b`) o `…_OBJECT_TO_FD` (`0x3d05`) | Dal gioco, un solo oggetto proprio in un file proprio |
| `NV0000_CTRL_CMD_OS_UNIX_GET_EXPORT_OBJECT_INFO` (`0x3d08`) | Dalla libreria, solo sul file prestato |
| `NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECTS_FROM_FD` (`0x3d0c`) o `…_OBJECT_FROM_FD` (`0x3d06`) | Dalla libreria, solo dal file prestato, un solo oggetto |

Se il file del driver non va, la libreria prova quello che l'owner ha già creato per il monitor. DMA-BUF non c'è: servirebbe un nodo DRM nel client. Quali di questi comandi usi davvero l'ICD è Aperto: il codice è chiuso.

**Sola lettura.** Nei sorgenti RM non offre un'importazione in sola lettura. La impone l'owner: ogni mappatura GPU di quell'oggetto, anche attraverso un duplicato, passa da lui e riceve `ACCESS_READ_ONLY`. Nei sorgenti il flag finisce nella tabella delle pagine della scheda. Vista CPU, context DMA, nuova esportazione, uso come memoria di un canale e uso come immagine del monitor sono rifiutati.

**Limiti.**

- Alla fine del gioco cessano prestiti e prese, ma un'immagine già importata resta leggibile finché la libreria non la elimina, cioè dopo pochi frame. Quella memoria non passa a nessun altro nel frattempo. Toglierla prima causerebbe un errore della GPU nella libreria. L'owner ne ammette al massimo 48 nomi.
- I 64 byte di note che il driver del gioco mette nel file arrivano al driver della libreria senza controllo. Su Linux è lo stesso tra un'applicazione e il compositore.
- Per copiare il file, il task della libreria nell'owner diventa root per tre chiamate, che non entrano in nessun driver. Se non riesce a tornare utente comune, la sua sessione termina.

Se l'importazione fallisce, il menu si apre lo stesso, con lo sfondo normale della libreria. Ogni tentativo scrive una riga `READY_SCANOUT_PORT lend=`. Durante esportazione e importazione ogni richiesta del driver scrive `READY_SHARE`, con comando, dimensione ed esito.

| Simulazione del 17 dicembre 2026, 1280×720 a 60 Hz | Risultato |
|---|---|
| Gioco diretto per un secondo | 60 flip, nessuna richiesta della libreria |
| Apertura, con il gioco in movimento | Al massimo un refresh tra due flip |
| Dal comando al primo frame composto sul monitor | 43 ms, di cui 23 per disegnarlo con SwiftShader. Prima della prova del menu circa 100 |
| Libreria ferma con un'immagine, monitor a 5 Hz | Il gioco ha sempre un'immagine libera e un flip per refresh |
| Primo frame composto, prima della dissolvenza | Uguale all'immagine del gioco, salvo 2 livelli dovuti al filtro |
| Menu aperto per 1,5 secondi | Da 74 a 90 immagini del gioco su 90 refresh, con due programmi che disegnano sulla stessa CPU |
| Menu sopra un gioco, confronto con la GPU del Mac | 3 pagine su 3 entro gli stessi limiti delle altre |
| Broker, migliaia di intrecci casuali con ASan, UBSan e TSan | Nessuna immagine modificata mentre qualcuno la legge |

SwiftShader su macOS non importa memoria esterna. Nella prova l'immagine del gioco entra nella libreria come pagine condivise in sola lettura, senza copie, dietro la stessa interfaccia. Le chiamate a RM sono provate solo contro un driver finto ([lent_memory_test.c](../Engine/Backend/tests/lent_memory_test.c)), il passaggio dei file sul vero kernel LKL senza scheda ([lent_file_test.c](../Engine/Backend/tests/lent_file_test.c)).

### Pagine web nella libreria

Un programma può mostrare immagini alla libreria invece che al monitor:
`ready_page_port_v1` ([ReadyPagePort.h](../Engine/Host/DirectVulkan/ReadyPagePort.h)),
con le regole in [Pages.c](../Engine/Backend/SharedLKL/Pages.c).

- Un flusso ha tre immagini di una misura e un nome casuale di 64 bit. Un
  programma ha al massimo quattro flussi, il proprietario sedici.
- Il prestito usa gli stessi file e gli stessi controlli delle immagini di
  un gioco sotto il menu. Conoscere il nome non basta: legge solo la sessione
  della libreria, e solo l'immagine che ha preso per ultima.
- Le immagini sono memoria della scheda del programma e contano come tale.

Provato offline con SwiftShader e con il proprietario simulato, non ancora
su una scheda.

### Giochi sul monitor

Un gioco che è client dell'owner arriva sul monitor con le stesse richieste della libreria. Nel suo processo non ci sono KMS, NVKMS né `VK_KHR_display`. Il codice comune ai due profili Wine è [ReadyPortPresent.cpp](../Engine/Host/DirectVulkan/ReadyPortPresent.cpp). Lo usano il layer Vulkan di Wine ARM64 ([ReadyVulkanPresentPort.inc](../Engine/Host/DirectVulkan/ReadyVulkanPresentPort.inc)) e l'host dei titoli Linux ([ReadyLinuxPort.inc](../Engine/Host/DisplayLibrary/ReadyLinuxPort.inc)). Sorgenti e Simulazione: sulla scheda non è ancora provato.

**Quando c'è una copia.** Dipende dalla swapchain del gioco:

| Swapchain del gioco | Lavoro della GPU per immagine |
|---|---|
| Dimensione del monitor, `B8G8R8A8_UNORM`, non più immagini di quelle offerte dal monitor (da 4 a 8) | Nessuna copia: il gioco disegna nell'immagine letta dal monitor |
| Dimensione del monitor, `B8G8R8A8_SRGB`, o più immagini di così, o usi particolari come `STORAGE` | Una copia |
| Altra dimensione | Un blit con filtro lineare, proporzioni conservate, bande nere |
| Altra dimensione in sRGB | Una copia e un blit: il filtro lavora sui valori codificati, come per UNORM |

Al gioco vengono offerti solo i formati BGRA8, quindi DXVK e vkd3d-proton ricadono nel primo caso quando rendono alla dimensione del monitor. HUD e overlay delle prestazioni sono dipinti nell'immagine del monitor, alla sua risoluzione, nello stesso invio alla GPU.

L'ultima barriera cede l'immagine a `VK_QUEUE_FAMILY_EXTERNAL` in `GENERAL`, come fa la libreria. Dopo una nuova acquisizione il gioco deve partire da `UNDEFINED`, come fanno DXVK e vkd3d-proton.

**Ritmo.** Un thread aspetta la fence della GPU e chiama `SHOW`, un altro aspetta la pagina di stato. Il thread di rendering non aspetta la GPU. Con FIFO ogni immagine ha il proprio refresh. Con MAILBOX vince l'ultima immagine finita. Con IMMEDIATE (`READY_PRESENT_MODE=immediate`, o Prestazioni › Personalizzato › Immediate, o, con la modalità Automatica, il VSync spento nel gioco insieme alla modalità bassa latenza: vedi `Engine/Host/DirectVulkan/ReadyAutoPresent.h`) il client chiede il tearing (`READY_SCANOUT_SHOW_TEAR`): un gioco davanti, senza menu, cambia il piano subito con un flip asincrono (`ready_kms_immediate_v1`), dove l'uscita lo permette. Altrimenti, e sempre con il menu aperto, vale come MAILBOX. Con la modalità Automatica il VSync del gioco decide in entrambi i Wine e su ogni uscita: acceso è FIFO, spento è MAILBOX (IMMEDIATE con la modalità bassa latenza). Ready offre al gioco tutte e tre le modalità; vkd3d-proton e DXVK le cambiano per present o ricreando la swapchain quando il gioco cambia il VSync. Il gioco usa almeno 4 immagini con FIFO e almeno 6 negli altri casi, mai più di 8. `READY_SWAPCHAIN_IMAGES`, `READY_FRAMES_IN_FLIGHT`, `READY_PRESENT_MODE` e `READY_PRESENT_ASYNC` conservano il loro significato. Con `READY_PRESENT_ASYNC=off` o un solo frame in volo, la presentazione torna dopo il flip.

**Cambio di sorgente.** Il primo flip tra due programmi, anche di pari rango, è sincronizzato al refresh. Lo stesso vale alla ripresa dal menu, dopo un cambio di uscita e dopo un'immagine FIFO o Mailbox. Per un flip asincrono devono consentire il tearing sia il fotogramma sul piano sia quello in arrivo, entrambi dello stesso gioco. La verifica avviene nell'owner in `Scanout.c` al momento della scelta del buffer. La prova `handoffs` di `Engine/Backend/tests/scanout_test.c` controlla quale dei due percorsi KMS viene effettivamente chiamato.

**Sopra la frequenza del monitor.** Tre immagini possono essere occupate fuori dal gioco: sul monitor, nel flip e in attesa. Senza VSync i frame in volo contano solo le immagini acquisite o ancora in lavorazione sulla GPU, e le altre servono a non far aspettare il gioco.

**Il flip a ridosso del refresh (dal 18 dicembre 2026).** Prima il thread `ready.scanout` dell'owner mandava il flip successivo appena finito il precedente, cioè subito dopo un refresh: l'immagine mostrata al refresh dopo era quella finita circa un refresh prima, e quelle finite nel frattempo si vedevano solo un refresh più tardi. Ora, per un gioco davanti senza menu, l'owner aspetta fino a poco prima del refresh e manda l'immagine più recente in quel momento. L'anticipo parte da 1,5 ms e si adatta: un refresh mancato aggiunge 0,5 ms, 240 refresh presi di fila tolgono 25 µs, mai sotto 0,3 ms. I refresh si ricavano dalla fine più precoce dei flip, perché il risveglio sulla fence la fa solo sembrare più tardi. Il thread ha la politica a vincolo di tempo di macOS, perché un'attesa ordinaria può finire con un millisecondo di ritardo. La libreria e il menu restano come prima.

| Variabile dell'owner | Effetto |
|---|---|
| `READY_SCANOUT_LATCH=0` | Flip subito, come prima |
| `READY_SCANOUT_LEAD_US=<100–8000>` | Anticipo fisso, senza adattamento |
| `READY_SCANOUT_TRACE=1` | Una riga `RK_SCANOUT_T` per flip: richiesta, refresh mirato, fine, griglia, anticipo |

Alla chiusura l'owner scrive `RK_SCANOUT latch=… lead_us=… caught=… missed=… torn=… age_ms p50=… p90=… p99=…`: refresh presi e mancati, flip con tearing, e l'età dell'immagine di un gioco dal suo `SHOW` alla fine del flip che l'ha messa sul piano.

**Bassa latenza per ogni gioco (Wine Linux).** `READY_LOW_LATENCY=on|ultra`, o Latenza nel profilo Prestazioni (`latency.mode`, la stessa impostazione di Wine ARM64), limita le immagini in volo all'acquisizione: con `on` il gioco prepara un'immagine mentre la GPU ne disegna un'altra, con `ultra` solo quando la GPU ha finito l'ultima. È il punto in cui DXVK, con `maxFrameLatency = 1`, trattiene già il frame successivo del gioco: il gioco legge l'input più tardi. La presentazione non diventa sincrona e il ritmo del monitor non cambia. Costa fps solo quando la GPU è il limite.

| Simulazione del 18 dicembre 2026, monitor a 100 Hz finto, gioco a 400 fps | Risultato |
|---|---|
| Flip a ridosso del refresh | 59–60 flip su 60 refresh, tutti entro 4 ms dal refresh, nessuno mancato (5 corse) |
| Flip subito (`READY_SCANOUT_LATCH=0`) | 61 flip, nessuno vicino al refresh |
| Età dell'immagine, mediana | Circa 18 ms prima, circa 2 ms ora |
| Tearing | 56 immagini su 56 con flip immediato, nessun flip ordinario |

Il monitor finto accetta un commit fino a 0,2 ms prima del refresh.

| Sulla scheda, 18 dicembre 2026: RTX 2080 Ti, DP-2 3840×2160 a 119,88 Hz, Rocket League (Wine Linux x86-64) nel menu a 360 fps, una corsa di circa 110 s per riga | fps | Dallo `SHOW` alla fine del flip, mediana / p90 / p99 | Refresh mancati |
|---|---|---|---|
| Flip subito (`READY_SCANOUT_LATCH=0`), due corse | 358,7–359,7 | 9,62 / 10,6–10,9 / 11,4–12,1 ms | — |
| Flip a ridosso del refresh, quattro corse | 355,6–359,9 | 2,4–3,6 / 3,6–4,9 / 4,7–7,1 ms | 1–3 su circa 13.000; anticipo finale tra 0,65 e 1,65 ms |
| IMMEDIATE (tearing), tre corse | 349–354 | 0,38 / 0,38 / 0,62 ms | — |

Le pause del gioco nel menu (da 40 a 370 ms, in metà delle corse, sia con il flip subito sia con quello a ridosso del refresh) vengono dal gioco: in quei momenti non arriva nessuno `SHOW` e lo scanout segue.

**Dove va il tempo del flip immediato** (traccia dei flip con `READY_IRQ_TRACE=1`, 7.041 flip, e `sample` dell'owner): dall'interrupt della GPU consegnato a Linux allo `SHOW` nell'owner 24 µs mediana (p99 90 µs), dallo `SHOW` all'inizio del commit 7 µs (p99 32 µs). Il commit asincrono dura 0,40 ms: circa 30–50 µs di CPU nel kernel, poi l'attesa dell'evento di flip completato (0,34 ms dall'inizio del commit all'interrupt). Il piano cambia dentro questa finestra; il momento esatto non si vede dal software. Un `IN_FENCE` toglierebbe solo i circa 30 µs tra interrupt e commit.

**Se il monitor cambia.** Senza monitor il gioco parte e gira alla frequenza dell'ultima modalità, o a 60 Hz. Le sue immagini vengono scartate finché non c'è un monitor. Con una nuova epoca la stessa swapchain continua: le immagini vecchie diventano sorgenti di un blit nelle nuove, anche con un'altra risoluzione. Il percorso senza copia torna alla swapchain successiva. Lo schermo che Wine descrive al gioco resta quello dell'avvio.

**Più swapchain.** Le immagini del monitor appartengono al `VkDevice`, non alla swapchain: ricrearla non le libera e non fa riapparire la libreria. Si vede la swapchain più recente tra quelle che hanno presentato. Le altre continuano al proprio ritmo, senza essere mostrate. Se presenta un secondo `VkDevice`, il monitor passa a lui, con un'immagine della libreria nel mezzo.

**Statistiche.** Fine della GPU e flip sono distinti. `flip_ns` alimenta i contatori, `vkWaitForPresentKHR`, i tempi di presentazione e Reflex. Senza EDID nel client non ci sono HDR e correzione dei primari del pannello.

| Simulazione del 17 dicembre 2026, monitor a 120 Hz salvo indicazione | Risultato |
|---|---|
| Pixel a dimensione nativa, sRGB e RGBA | Identici |
| FIFO, 240 immagini, dirette e scalate | 240 flip, nessun refresh saltato |
| Dalla fine della GPU a `SHOW`, gioco più lento del monitor | Da 3 a 6 µs mediana, 20 µs massimo |
| MAILBOX e IMMEDIATE a 60 Hz, circa 16.000 immagini al secondo | Un flip per refresh, mai un'immagine più vecchia del necessario |
| Gioco coperto, 120 immagini | Da 975 a 995 ms, flip di nuovo regolari dopo |
| 26 swapchain ricreate, due vive insieme | 4 immagini in tutto, la libreria non riappare |
| Durata di `vkQueuePresentKHR` nel layer ARM64 | Da 1 a 5 µs mediana |
| Occupazione massima del thread Qt nell'host Linux | Da 53 a 145 µs |

I tempi dipendono da SwiftShader e da immagini piccole: provano l'ordine delle operazioni, non le prestazioni della scheda.

### Grafica identica

[test_library_pixels.py](../Scripts/test_library_pixels.py) fa disegnare allo stesso istante sette pagine di prova alla GPU del Mac e al percorso nuovo, e confronta ogni canale di ogni pixel. Il driver Vulkan è SwiftShader, il monitor è simulato, il client è quello vero.

| 1920×1080, scala 1 | Risultato del 17 dicembre 2026 |
|---|---|
| Pixel uguali | dal 94,6% al 99,9%, secondo la pagina |
| Differenza massima | 2 livelli su 255 |
| Nelle zone di colore uniforme | al massimo 1 livello |

A scala 1,25 (1280×720) e 1,5 (1600×900) restano al massimo 42 pixel su circa un milione con differenze maggiori. Quelli esaminati sono sul bordo arrotondato di una copertina: la scheda del gioco inizia a metà di un pixel, Qt legge la maschera con il texel più vicino e, con ogni probabilità, le due GPU scelgono quello accanto. Il limite del test è un pixel ogni 10.000, solo sui bordi.

**Sulla scheda.** RTX 2080 Ti, monitor DisplayPort a 3840×2160 e 119,88 Hz, scala 2, confronto con la GPU del Mac:

| Grandezza | Risultato del 17 dicembre 2026 |
|---|---|
| Pagine entro i limiti | 7 su 7 |
| Pixel uguali | dal 77,2% al 99,6%, secondo la pagina |
| Differenza massima | 2 livelli su 255. Fanno eccezione un pixel in «Download» e uno nel pannello modale, su 8,3 milioni |
| Nelle zone di colore uniforme | 1 livello, 2 sullo sfondo sfumato della pagina di un gioco |
| Puntatore in movimento | da 117 a 120 immagini al secondo, circa 4 ms ciascuna |
| Pagina ferma | nessuna immagine |
| Flip | 923, nessuno rifiutato |
| Picco DMA | 330.924.032 byte |

Nelle zone uniformi il limite del test è 1 livello in simulazione e 2 sulla scheda: NVIDIA e Apple arrotondano ogni fusione in modo diverso.

Il testo è uguale perché i caratteri sono disegnati dalla CPU con CoreText. Il plugin `cocoa` di Qt spostava invece ogni scritta, con una spaziatura più stretta. I due percorsi usano quindi il plugin `offscreen`.

## Costo rispetto al percorso in process

Stesso codice, stesso ICD e stessa scheda: prima nell'owner, poi in un client isolato, poi di nuovo nell'owner, con una sola acquisizione. Mediane in microsecondi sulla RTX 2080 Ti, client arm64 nativo. «Prima» è la versione con il socket.

| Operazione | In process | Isolato | Rapporto | Rapporto prima |
|---|---|---|---|---|
| Registrazione di 2.000 comandi | 111 | 111 | 1,00 | 0,99 |
| Invio e attesa della fence | 88,7 | 97,7 | 1,10 | 1,13 |
| Creazione di un `VkDevice` | 58.482 | 61.751 | 1,06 | 1,13 |
| VRAM 64 KiB, alloca e libera | 191 | 225 | 1,18 | 1,85 |
| VRAM 4 MiB, alloca e libera | 942 | 1.010 | 1,07 | 1,16 |
| Memoria visibile 64 KiB, alloca e libera | 179 | 195 | 1,09 | 1,78 |
| Memoria visibile 2 MiB, alloca | 290 | 261 | 0,90 | 2,43 |
| Memoria visibile 16 MiB, alloca | 1.446 | 1.115 | 0,77 | 2,25 |
| Fence, crea e distrugge | 212 | 271 | 1,28 | 1,61 |
| Invio e attesa, due thread allocano con pause da 0,5 ms | 122 | 129 | 1,06 | 6,1 |

Sono tre corse per il percorso in process e quattro per quello isolato. Le misure «prima» vengono da tre corse precedenti.

**Raffiche senza pause.** Con la politica predefinita di macOS il mutex interno dell'ICD favorisce chi lo ha appena rilasciato: nel percorso in process un frame è rimasto fermo circa 4 secondi. I client isolati usano mutex equi. `READY_ELF_FAIR_MUTEX=1` li attiva anche nel percorso ordinario, dove restano spenti. A parità di mutex, una sola corsa in process:

| Raffica | In process, equo | Isolato | Rapporto |
|---|---|---|---|
| Frame con due thread che allocano senza pause, mediana | 909 µs | 948 µs | 1,04 |
| Quattro thread, operazioni al secondo | 4.792 | 4.730 | 0,99 |
| Due client o due device, operazioni al secondo in totale | 4.152 | 3.845 | 0,93 |

I mutex equi alternano i thread a ogni operazione. La singola allocazione contesa sale da 0,19 a 0,83 millisecondi e il totale di quattro thread cala del 9%, in cambio di nessun blocco di secondi.

**Cosa resta.** L'attesa della fence costa 9 microsecondi in più e la creazione di una fence circa 60. Nelle allocazioni piccole il 99° percentile resta più alto, per esempio 229 contro 177 microsecondi per 64 KiB visibili. L'attesa attiva usa più CPU: da 1,1 a 2,3 volte per operazione nelle allocazioni fino a 4 MiB, 1,5 nell'invio con attesa. Il picco DMA del confronto è salito da 255.918.080 a 281.657.344 byte.

Durante il confronto i messaggi diagnostici del laboratorio sono spenti. Sono prove sintetiche con un tetto DMA di 384 MiB. Il gioco è misurato sotto.

## Un gioco vero: Cyberpunk 2077

Benchmark integrato, gioco 2.5, 2560×1440, impostazioni raster Ultra, senza ray tracing, DLSS e altri upscaler. RTX 2080 Ti, Mac M4 da 16 GB. Stessa app, stesso Wine ARM64 con FEX, stessi DXVK e VKD3D-Proton, stessa presentazione nella finestra del Mac, prefissi uguali, cache shader attive e già calde. Cambia solo `ReadyGPU.dylib`: in process oppure client dell'owner separato. Tre corse ciascuno, alternate, il 17 dicembre 2026.

| Media di tre corse | In process | Isolato |
|---|---|---|
| Fps medi (minimo e massimo delle corse) | 42,79 (42,65-42,89) | 43,57 (43,33-43,73) |
| Fps minimi della scena | 34,1 | 34,0 |
| Tempo per frame, mediana | 23,15 ms | 22,53 ms |
| 95° percentile | 29,34 ms | 29,44 ms |
| 99° percentile | 34,22 ms | 33,51 ms |
| 1% dei frame più lenti | 26,6 fps | 27,3 fps |
| CPU negli ultimi 60 secondi (minimo e massimo) | 4,40 core (4,39-4,40) | 4,72 core (4,63-4,80) |
| Somma delle memorie dei processi | 9.103 MiB | 9.540 MiB |

Gli fps sono vicini, la CPU del percorso isolato è più alta di circa 0,3 core. L'owner ne usa 0,10. A questo carico il limite sembra la GPU. Dove limita la CPU, il nuovo percorso può essere più lento, e non è stato misurato. La somma delle memorie può contare due volte le pagine condivise.

**Da dove veniva il core in più del 16 dicembre.** Quelle corse non salvavano la cache shader di NVIDIA e mostravano 5,77 contro 4,60 core. Il lavoro in più è del compilatore di shader del driver. A cache spenta il suo thread principale usa 97 secondi di CPU nel percorso isolato e 14 in quello in process, una corsa ciascuno. Le due differenze trovate:

- nel percorso isolato il driver chiedeva `/proc/stat` centinaia di volte e non lo trovava. Ora il client legge i contatori dei processori del Mac ([CPULoad.h](../Engine/Backend/SharedLKL/CPULoad.h)), senza richieste all'owner. La compilazione in background parte dopo e lo stesso thread scende a 56 secondi;
- nel percorso in process risponde il kernel LKL, che dichiara un solo processore sempre occupato, anche da fermo (provato senza scheda). Se ne deduce che il driver rimanda quel lavoro per tutta la sessione.

A cache spenta la CPU degli ultimi 60 secondi resta quindi 5,89 core contro 4,61: il lavoro viene fatto, non evitato. Con la cache attiva si fa in gran parte una volta sola. Il percorso in process non è stato cambiato.

**Chiusura.** Dopo un crash del gioco macOS ha trattenuto per 37 secondi una copia della sua memoria, e l'owner, che aspettava 2 secondi, teneva la scheda per sempre. Ora ricontrolla finché i riferimenti tornano alla base e solo allora rilascia. Le 9 corse isolate successive hanno rilasciato la scheda. Il crash non si è ripetuto, quindi quel caso non è riprovato sulla scheda.

Differenze rimaste tra i due percorsi: le riserve di pagine del driver sono spente solo in quello isolato. I circa 4 MB che il driver registra da sé non passano dalla cache della GPU, perché RM non ne concede una vista CPU diretta.

**Cosa è servito.** Una riserva esportabile da 2 GiB (`READY_LKL_EXPORT_MB`), viste fino a 256 MiB, 1.024 file evento e due comandi in più, entrambi limitati agli oggetti del client o a un colore di cancellazione. La memoria che l'ICD alloca da sé e poi registra viene sostituita allo stesso indirizzo da pagine della riserva, con lo stesso contenuto: il kernel non blocca mai pagine scelte dal client.

**Budget DMA.** OpenPCI apre ogni sessione con 512 MiB, che non bastano al gioco. L'owner alza il tetto a 2.047 MiB prima della prima registrazione e mappa la memoria solo quando serve. [DMA_MULTIPROCESS.md](DMA_MULTIPROCESS.md#durata-pressione-e-arresto) descrive come torna al Mac. Nel percorso isolato il picco è stato di 1.153.859.584 byte.

Non provato: il monitor collegato alla scheda, DLSS, ray tracing, sessioni lunghe, l'uscita forzata del gioco con lavoro in corso, AMD.

L'avvio è `shared-owner --program LOADER BACKEND MOTORE --wine GIOCO ARGOMENTI`, con il `ReadyGPU.dylib` di `client/` in una copia privata del motore. La cache shader del driver va in una cartella del Mac elencata in `READY_ELF_HOST_DIRS` e indicata in `__GL_SHADER_DISK_CACHE_PATH`: senza, va persa a ogni uscita.

## Wine x86-64: Rocket League

Menu principale `MENU_Main_p`, launcher Epic originale, nessuna partita. 2560×1440, limite del gioco a 360 fps, presentazione Mailbox con tre immagini, ritorno PyroWave nella finestra del Mac. RTX 2080 Ti, Mac M4. Cambia solo `ReadyGPU.dylib`: in process oppure client dell'owner separato. Cinque corse ciascuno, alternate, il 17 dicembre 2026, 60 secondi a partire da 20 secondi dopo il primo frame.

| Media di cinque corse | In process | Isolato |
|---|---|---|
| Fps medi (minimo e massimo delle corse) | 295,5 (294,0-297,3) | 295,3 (292,6-296,8) |
| Tempo per frame, mediana | 3,36 ms | 3,34 ms |
| 99° percentile | 4,76 ms | 4,74 ms |
| 1% dei frame più lenti | 164 fps (136-202) | 158 fps (94-196) |
| Frame oltre 20 ms in ogni corsa | 1, 0, 6, 3, 2 | 13, 5, 1, 1, 1 |
| CPU | 2,06 core | 2,01 core |
| Somma delle memorie dei processi | 6.664 MiB | 7.147 MiB |
| Picco DMA | 428.310.528 byte | 474.267.648 byte |

Gli scatti in più del percorso isolato sono nelle prime corse, anche in quella di prova che le ha precedute, e poi spariscono. La causa non è dimostrata. Nelle ultime due corse, tracciate, nessuna richiesta all'owner ha superato 2 ms nei 60 secondi misurati. `READY_SHARED_SLOW_US=2000` ripete quel controllo. Nessuno dei due percorsi raggiunge il limite di 360, e il motivo non è stato misurato.

Il client è l'app intera: `shared-owner --program LOADER BACKEND READY.app/Contents/MacOS/ReadyEngine --launch-installed-game …`, con il `ReadyGPU.dylib` di `client/` in una copia privata dell'app. L'owner aspetta la connessione finché l'app vive. Servono `READY_DISPLAY_LIBRARY_STREAM=pyrowave` e `READY_DISPLAY_LIBRARY_LOCAL=1`, perché il client non vede i monitor della scheda.

La base era la build del 16 dicembre (`5033196`) con due modifiche: il [posto del gioco](../Engine/LinuxWine/README.md#private-wine-process-family-and-eac-initialization) e il modulo schermo collegato al Qt dell'app. I sorgenti attuali contengono la prima e superano il controllo del compilatore, ma non sono stati provati con il gioco.

Non provato: partite, ingresso in una sessione protetta, uscita sul monitor della scheda, AMD.

## Wine x86-64: ogni processo il suo driver

Predefinito dal 17 dicembre 2026 su NVIDIA. Stato: **Hardware** per Rocket League, **Simulazione** per il passaggio da programma a programma.

Su Linux il gioco è il processo che il suo launcher ha creato. In Ready accade lo stesso: ogni processo del titolo entra nell'owner come membro della famiglia e, alla prima chiamata Vulkan, apre il proprio ICD. Nessun processo disegna per un altro.

Un discendente nasce da `fork()` e macOS non dà a una copia tutto ciò che dà a un programma: il driver NVIDIA perde x18 e Metal il suo compilatore. Misura senza scheda, con il driver vero e un owner simulato: la copia si ferma con SIGSEGV 3 volte su 3, la stessa copia diventata programma apre il driver 3 volte su 3. Per questo, quando il guest chiama `execve`, il motore riavvia `ReadyEngine --linux-title-again` nello stesso processo (`posix_spawn` con `POSIX_SPAWN_SETEXEC` e pagine da 4 KiB). Il PID resta lo stesso, e con lui il diritto Mach che ammette la famiglia. Ciò che Linux conserva in un `execve` passa in un file anonimo ereditato: identità, cartella, maschera e segnali in attesa, timer, descrittori con il loro stato. Il primo processo Linux resta nel proprio programma e carica la nuova immagine al suo interno. Anche la domanda sul modo del monitor, che apre il driver, gira in un programma nuovo (`--linux-title-mode`).

[exec_handoff.c](../Engine/LinuxWine/tests/exec_handoff.c) sostituisce Wine in una copia usa e getta dell'app e controlla 14 casi: PID e genitore, file e offset, socket con stato e opzioni, socket in ascolto, `SCM_RIGHTS`, memfd ed eventfd, segnali bloccati, ignorati e in attesa, `alarm`, cartella, umask, 2.000 argomenti e variabili, lock, `execve` da un thread, 21 `execve` di fila, stati di uscita, `posix_spawn` e `vfork`, orfani, 160 avvii a gruppi di 32. Passano 14 su 14, a 17 ms per avvio. Con il motore originale fallivano i socket, che diventavano tutti non bloccanti o non accettavano più connessioni, e `alarm`. Ogni avvio costava 350 ms per la riserva dello spazio degli indirizzi. Le correzioni sono in `lkd-resident.patch` e `fexdarwin-resident.patch`.

Rocket League, menu principale, 3840×2160 Mailbox sul monitor della RTX 2080 Ti (DP-2), limite 360, qualità bassa scelta dall'utente, 60 secondi dopo 20 dal primo frame:

| Corsa | Fps medi | Mediana | 1% più lento | Frame più lungo | EAC |
|---|---|---|---|---|---|
| Un solo processo disegna (prima) | 359,67 | 2,78 ms | 309,8 | | spento |
| Ogni processo il suo driver, prova 3 | 358,27 | 2,77 ms | 290,4 | 46,5 ms | attivo |
| Ogni processo il suo driver, prova 4 | 354,48 | 2,81 ms | 313,0 | 6,3 ms | attivo |

Il renderer è il processo del gioco. Nel `Launch.log` compaiono `[EAC][Client] Init: registered` e `EAC: bAntiCheatEnabled=(True)`. Rilascio con prova completa in tutte le corse, `quarantined=0`. Una corsa su due ha chiuso con `-16` invece di 137: ora le righe `READY_LINUX_LIVE` dicono quale processo la famiglia considera ancora vivo. `READY_LINUX_PER_PROCESS=0` torna al percorso precedente.

Build ufficiale (patch e sorgenti fissati, script del repo), nessuna variabile: 354,65 fps, 1% più lento 296,4, EAC attivo, rilascio completo.

### Wine ARM64

Stesso schema, predefinito anche qui. Ogni processo Windows di Wine ARM64 è già un programma avviato con `posix_spawn`, quindi non serve ripartire. Il titolo entra nel servizio come famiglia, anche senza la libreria sul monitor (`run_with_own_service`). Il primo processo apre il driver all'avvio. Un processo figlio parte con la facciata di `libReadyWineVulkan.dylib`, che mostra la scheda per l'enumerazione. Alla prima richiesta Vulkan chiama `ready_wine_gpu_on_demand` e apre il proprio driver. I programmi di sistema di Wine (explorer, services, winedevice e simili) restano sulla facciata: explorer usa Vulkan solo per elencare le schede.

Sulla RTX 2080 Ti, senza l'interfaccia di Ready, con l'immagine sul monitor della scheda: un lanciatore Win64 avvia `draw.exe`, che apre il proprio driver e disegna 120 immagini su 120, 0 errori. Il servizio registra solo il lanciatore e `draw.exe`; i 9 processi di sistema restano sulla facciata. Rilascio completo.

Il benchmark di Cyberpunk 2077 con Ready, Wine ARM64, 2560×1440 Ultra sul Mac, ha dato 42,81 fps (minimo 34,3) contro i 43,67 della prova precedente con un solo programma. In quella corsa anche explorer aveva aperto un driver: è il motivo dell'esclusione dei programmi di sistema, che dopo è stata provata solo con il lanciatore di prova.

Non provato: partite online, un titolo ARM sul monitor della scheda avviato dall'interfaccia di Ready senza la libreria sul monitor.

## OpenPCI

Questo percorso usa la DEXT 1.30 (93) installata, senza modifiche. La bozza 1.31 di concessioni per client compila non firmata e i suoi test software passano. Non è stata installata e non sostituisce la `mmap` attesa dall'ICD.

## Riproduzione

Serve un kernel compilato con la patch della riserva di questo stesso albero: dal 18 dicembre `export-reserve` prova anche i buffer amdgpu (TTM) e lo scope rigido, quindi un kernel compilato prima si ferma in `export_reserve_test.c`. `ENGINE_BUILD` è la directory dei prodotti, fuori da `/Users` perché la sandbox dei client la legge.

Solo CPU, in una directory nuova fuori da `/Users`:

```sh
python3 -B Scripts/test_nvidia_lkl.py --work "$WORK" --engine-build "$ENGINE_BUILD" --nv-archive "$NVIDIA_SOURCE"
```

La preparazione esegue anche [test_gpu_service.py](../Scripts/test_gpu_service.py): il servizio con processi veri sul kernel LKL senza scheda, poi con il codice delle richieste vero e un RM simulato che riusa subito ogni finestra libera, anche con ASan, UBSan e TSan. I client controllano ogni byte delle proprie finestre. Tre errori introdotti apposta nella prova sono stati tutti rilevati. Lo script funziona anche da solo.

Esegue inoltre `range-grant`, che prova con processi reali client occupati, in sola lettura, ostili, sostituiti e riavviati, e `export-reserve`, che prova la riserva nel kernel LKL senza PCI. `--check` controlla la disponibilità senza acquisire la scheda. `--hardware` richiede `--query` e `--dma-results` e va eseguito in background fino al termine.

I giochi sul monitor, senza scheda, finestre o Wine:

```sh
python3 -B Scripts/test_game_port.py --engine-build "$ENGINE_BUILD" --icd "$SWIFTSHADER" --qt "$QT"
```

L'esito atteso è `native_multiprocess`. Il protocollo è compilato solo con `READY_LKL_CONTROL_LAB`: i moduli ordinari non lo contengono, quindi per tornare alla versione stabile basta usare quelli.
