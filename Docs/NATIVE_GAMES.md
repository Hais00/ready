<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Giochi macOS dentro Ready

Per ogni titolo, selezionare la versione macOS in **Opzioni → Versione** e la GPU in **Opzioni → Grafica**. La scelta vale per quel profilo e per la sola versione Mac. Il motore Windows conserva la propria configurazione. Il cambio di dispositivo avviene all'avvio del gioco.

| Scelta | Come parte la sessione |
| --- | --- |
| Automatica | Ready cerca un dispositivo Metal rimovibile associato alla scheda PCI. Se manca, prova il percorso Vulkan per un titolo ARM64 che importa Metal. Un errore di inizializzazione può riportare la sessione su Apple prima dell'avvio del gioco. |
| GPU Apple | Il gioco Metal usa direttamente la GPU Apple. Ready espone il dispositivo della finestra anche alle API di enumerazione Metal, senza avviare il traduttore Vulkan. |
| AMD o NVIDIA | Ready richiede la scheda selezionata e verifica l'identità PCI. Se macOS pubblica già un dispositivo Metal corrispondente lo preferisce e verifica il primo drawable. Altrimenti usa il renderer Metal su Vulkan di Ready, [nel processo del gioco](#renderer-nel-processo-del-gioco). Se la scheda manca, l'avvio viene rifiutato. |

Una voce Vulkan nella tabella delle librerie importate può indicare che il programma possiede un renderer proprio. Ready lascia quel percorso fuori dalla traduzione automatica. Per un binario misto l'utente può richiedere esplicitamente Metal. Gli import da soli non dimostrano né la compatibilità né il dispositivo effettivamente scelto dal gioco.

## Uscita e misure

| Destinazione | Lavoro sulla scheda esterna | Dati restituiti al Mac |
| --- | --- | --- |
| Monitor della scheda già usato dalla libreria | Rendering in VRAM, copia o ridimensionamento GPU verso il servizio di presentazione di Ready | Conferme e input. Nessun framebuffer di ritorno |
| Finestra Mac con framebuffer | Rendering e copia dei pixel BGRA8 | Righe di pixel senza padding, scritte nella IOSurface acquisita da Ready |
| Finestra Mac con PyroWave | Rendering e codifica GPU della texture | Un pacchetto compresso per fotogramma. Il decoder Metal di Ready ricostruisce l'immagine sul Mac |

La destinazione e il trasporto provengono dalle impostazioni di schermo e streaming del motore. Con la libreria sul monitor della scheda e il gioco impostato su **Finestra del Mac**, il gioco torna al Mac via framebuffer o PyroWave. Per la presentazione diretta serve anche il monitor già attivo sulla scheda selezionata. PyroWave usa lo stesso `StreamSettings` e la stessa funzione `ready_stream_preset` degli altri motori. Bitrate e crominanza si aggiornano a un confine di fotogramma tramite la telemetria della sessione. In automatico contano le dimensioni effettive della texture. La selezione manuale conserva 4:2:0 o 4:4:4 e il bitrate richiesto entro i limiti del codec. L'uscita eGPU diretta usa l'owner che già controlla quel monitor. La finestra del Mac resta disponibile come destinazione di ritorno quando Ready non sta pilotando tale schermo.

Il contatore delle presentazioni dell'host misura le richieste accettate. Solo un timestamp positivo di Metal o del cambio di buffer del monitor costituisce una conferma di visualizzazione. I test con finestra nascosta riportano le presentazioni accettate. Vedere [misure e limiti](NATIVE_GAME_RESULTS.md).

## Componenti

- [NativeGamePreflight](../Sources/ReadyLauncher/Play/NativeGamePreflight.swift) controlla Mach-O, architettura, protezioni e firma prima di preparare la finestra. Per il runtime hardened servono gli entitlement originali [allow-dyld-environment-variables](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.allow-dyld-environment-variables) e [disable-library-validation](https://developer.apple.com/documentation/bundleresources/entitlements/com.apple.security.cs.disable-library-validation) del gioco. La firma di Ready non li concede a un altro processo. Ready non modifica il bundle del gioco, le autorizzazioni Steam o l'anti-cheat.
- [ReadyHostedGameShim](../NativeEmbedding/ReadyHostedGameShim.m) mantiene la finestra logica e l'input del gioco dietro la finestra di Ready, in modalità accessoria. Il produttore AppKit gestisce il percorso Intel e quello OpenGL. Il renderer ARM64 esterno è riservato ai titoli Metal compatibili.
- [ReadyNativeGPUChannel](../Sources/ReadyLauncher/Play/ReadyNativeGPUChannel.swift) prepara la scheda per il gioco. Nel percorso ordinario il renderer è nel processo del gioco e il servizio della scheda lo ammette come unico visitatore ([ammissione](#ammissione-del-gioco)). Con il renderer separato avvia il client nella sessione GPU ammessa, e il keeper consegna al solo processo del gioco un socket anonimo dopo i controlli sulla sessione, il componente e l'installazione. In questo caso il gioco non riceve il socket dell'owner. I messaggi contengono valori Metal, dati e identificativi locali alla sessione.
- [ReadyNativeGPU](../Engine/NativeGames/) carica il loader e il client del bundle. La selezione richiede vendor, device, indirizzo PCI e implementazione corrispondenti. Il traduttore riceve il dispositivo reale e la sua tabella di funzioni Vulkan. I profili JSON sono solo dati di test.
- Il client usa le API Rust [metal2vulkan](https://github.com/steelbrain/metal2vulkan/tree/b708b83fd279bdd1074c0431905e0cb5a9361824) per le librerie, la generazione SPIR-V, le pipeline e l'esecuzione. Il [lock](../Engine/NativeGames/source.json) fissa la revisione e le patch locali. La patch della memoria consente un anello dei parametri in memoria coerente quando la VRAM non è mappabile. Quella di presentazione presta al consumer l'immagine BGRA privata finché viene completato il lavoro sulla stessa coda. La patch BC abilita le texture compresse a blocchi se il dispositivo le dichiara. `sampler-cause.patch` distingue le cause per cui il compilatore rifiuta un campionamento. La patch SIMD permette istruzioni `air.simd_ballot.i32` con maschere separate per ogni gruppo logico da 32 lane. Il confronto di profondità su array 2D accetta anche il valore zero del parametro di controllo nella sola variante f32 verificata con [DepthCompare](../Tests/NativeBench/DepthCompare/README.md). Il processo di build applica le patch in ordine e verifica l’impronta dell’intero albero esportato.
- Il renderer separato usa la stessa convenzione di chiamata di ReadyWebGPU e ReadyGPUOwner. Il registro x18 deve essere conservato anche dopo un'interruzione su un thread di lavoro. Verificare anche la versione SDK nel comando di caricamento del binario con `vtool -show-build`.

## Memoria e compatibilità

La scelta esplicita di Apple mantiene il percorso Metal anche se sono collegate altre schede. Il test di sviluppo su M4 può eseguire il traduttore sul driver Vulkan Apple di Ready per controllare i risultati dei singoli carichi. Quel modulo Rust viene compilato soltanto per i test.

Su una scheda discreta la memoria resta fisicamente separata. Il frontend presenta al gioco una vista CPU dei buffer condivisi e registra i cambiamenti a pagine da 4 KiB, con ritaglio dei bordi e fino a 32 intervalli coalescenti. I grandi buffer e le texture rimangono in VRAM quando disponibile. Le copie usano uno spazio di transito riutilizzato. Le maschere di scrittura derivano dalle pipeline compute e render. Per scritture indirette il client tiene conto anche degli indirizzi esportati e degli heap dichiarati. Sui grandi buffer condivisi il renderer confronta le pagine con l’ultima copia inviata e ritrasmette quelle modificate. La copia di riferimento è limitata a 256 MiB per sessione e una lettura completa resta sempre disponibile. Dopo la consegna alla GPU, il gioco deve rispettare le normali regole Metal di sincronizzazione.

Dopo la negoziazione dell'anello di memoria condivisa, un thread dedicato legge e verifica le richieste mentre il renderer registra i comandi Vulkan. Il runtime gestisce in parallelo l'invio e il completamento. I segnali e le attese di `MTLEvent` e `MTLSharedEvent` dividono la registrazione in segmenti. Una coda che attende un valore lascia avanzare le altre. Le fence tra encoder ordinano il passaggio completo. Il compute può usare la modalità seriale o concorrente dichiarata dal gioco. Non si esportano eventi verso processi esterni.

Per i buffer mappati che il renderer mantiene in VRAM, `DirtyPages.metal` confronta sulla GPU le pagine da 4 KiB con la versione precedente. Passano alla memoria di transito le pagine cambiate e gli indicatori delle differenze. Il primo trasferimento è completo. Il limite complessivo delle copie di riferimento sulla scheda è 128 MiB. Se il dispositivo non supporta il confronto o il limite è esaurito, il renderer usa la lettura completa. Un errore dopo l’invio alla scheda rimane un errore della sessione.

Gli aggiornamenti CPU di uno stesso buffer possono essere raggruppati fino a 32 intervalli e 16 MiB per richiesta. Gli aggiornamenti più grandi mantengono il trasferimento seriale. Il tetto di 64 MiB per un command buffer include i comandi e i dati in linea, anche in presenza di eventi e passaggi paralleli.

La preparazione delle copie salta i buffer CPU mai mappati. Alla prima dichiarazione di un heap, il command buffer tiene aperto un intervallo di utilizzo. Se una risorsa viene rilasciata, Ready ne rinvia il ritiro fino alla chiusura degli intervalli che possono ancora raggiungerla. Per i buffer che richiedono una copia di transito, le dichiarazioni condividono un gruppo di riferimenti. La visibilità CPU viene ricontrollata alla cattura, anche dopo un’attesa. Ogni cattura ha un identificatore distinto, così più dichiarazioni dello stesso buffer non richiedono confronti ripetuti.

I buffer gestiti che ricevono [didModifyRange](https://developer.apple.com/documentation/metal/mtlbuffer/didmodifyrange%3A) memorizzano gli indici delle pagine segnalate dal gioco. Le scritture successive richiedono la notifica prevista da Metal. Per lo storage condiviso e i puntatori esterni rimane necessario osservare anche le scritture senza notifica. Il frontend confronta i byte con la copia precedente, senza dipendere dai flag di copia delle pagine virtuali. Su blocchi di almeno 4 MiB allocati da Ready il confronto produce in parallelo una mappa, con un byte per pagina. Se manca memoria per la mappa, la scansione resta seriale. Il frontend conserva la copia dei dati modificati prima dell’invio.

Su AMD e NVIDIA, per gli upload verso buffer in VRAM fino a 8 MiB per richiesta, il renderer prepara la copia successiva mentre la GPU esegue la precedente. Usa al massimo due aree di transito aggiuntive per un totale di 16 MiB. La coda conserva l’ordine delle copie. I comandi del gioco, le letture, il rilascio, il riuso e la chiusura attendono la copia pendente. Se non è disponibile lo spazio aggiuntivo o la richiesta è più grande, resta il percorso sincrono.

Gli heap automatici e a posizionamento esplicito mantengono le prenotazioni delle risorse e delle relative viste. Gli heap automatici di grandi dimensioni possono essere divisi in blocchi da 1 GiB. Una singola allocazione deve stare in un blocco. Le texture private su heap automatici possono conservare le proprie viste anche quando la memoria viene riutilizzata. Il gioco deve sincronizzare gli accessi e reinizializzare i contenuti dopo una sovrapposizione, secondo le [regole di Metal](https://developer.apple.com/documentation/metal/mtlresource/makealiasable%28%29). Per gli argomenti indiretti il frontend usa gli indirizzi GPU, gli identificatori di risorsa e le dichiarazioni `useResource` e `useHeap` del dispositivo della sessione.

Il percorso tradotto supporta un sottoinsieme delle API Metal classiche. Per compilare sorgenti MSL all'avvio servono Xcode e il Metal Toolchain sul Mac. Si accettano la versione del linguaggio e l'opzione fast math. Le altre opzioni di compilazione possono essere rifiutate.

- Il disegno indicizzato, il disegno indiretto e il dispatch indiretto consumano gli argomenti dei buffer sulla GPU. La distanza tra vertici può essere fissa o definita al momento del binding.
- Un passaggio può avere fino a otto destinazioni colore con blending indipendente, una sola destinazione di profondità o depth e stencil sulla stessa sottorisorsa. Sono previsti test stencil separati per le due facce, interrogazioni di visibilità, azioni di salvataggio differite, barriere, viewport e ritagli multipli.
- Con `MTLParallelRenderCommandEncoder`, i thread registrano flussi separati. Ready li riproduce sullo stesso command buffer nell’ordine di creazione, con stato iniziale indipendente. I passaggi intermedi conservano le destinazioni e le ricaricano per il passaggio successivo. La registrazione è parallela. Il traduttore decide quali passaggi Vulkan può riunire.
- Il renderer convalida i tipi e le dimensioni dei comandi prima dell’esecuzione. Il gioco è responsabile dei conteggi prodotti sulla GPU e della sincronizzazione delle sue risorse.

Per `MTLFunctionConstantValues`, Ready accetta fino a 64 costanti scalari per indice. Conserva i bit di float, half, int, uint, short, ushort, char, uchar e bool. Salva una copia immutabile per funzione e controlla che la pipeline usi la libreria e il nome corretti. I valori per nome e i vettori restano esclusi.

Sono previste texture 1D, 2D, 3D, array, cubi, livelli mip e viste di texture e buffer. Si usa un campione per pixel. I limiti del bridge comprendono 16.384 texel per lato per le immagini 2D, 2.048 per lato per i volumi, 2.048 slice e 512 MiB per risorsa. I buffer sono limitati a 1 GiB. La generazione di mipmap esclude i formati compressi, di profondità e float a 32 bit. L'uscita diretta e PyroWave usano BGRA8Unorm. La finestra in framebuffer accetta anche BGRA8Unorm sRGB.

I giochi che richiedono funzioni specifiche delle GPU Apple, MetalFX, ray tracing, Metal 4, MSAA, resolve, rendering multistrato, `MTLIndirectCommandBuffer`, argument encoder complessi o costanti non supportate possono non partire oppure interrompersi. Nessun cambio a caldo della memoria di un gioco già in corso. La presenza dei due entitlement è un prerequisito per un binario hardened, non una certificazione che tutte le sue API siano disponibili.

## Test riproducibili

- [MetalBench ARM64, scene Glass e Forest, traduzione e confronto su Apple](../Tests/MetalBench/README.md)
- [Guest macOS, firma e superficie](../Tests/NativeHosted/README.md)
- [Benchmark ARM64 e campionamento](../Tests/NativeBench/README.md)
- [Trasporto NVIDIA simulato](../Tests/NativeNVIDIA/README.md)
- [Pannello software e broker di presentazione](../Engine/NativeGames/tests/README.md)

I test usano codice originale, il benchmark open source MetalBench, shader pubblici indicati nei relativi file e dati sintetici. Nessuna prova con giochi di terzi va dedotta dal superamento del test di una superficie.


## Invio asincrono e memoria condivisa

Il canale descritto qui è quello del renderer separato. Nel processo del gioco le stesse richieste passano per una coda in memoria, senza anello né socket ([dettagli](#renderer-nel-processo-del-gioco)). Le copie in VRAM e i descrittori valgono per entrambi.

Il frontend ARM64 e il renderer negoziano le capacità all'apertura del canale privato. Su macOS il renderer crea e scollega immediatamente dal nome una regione POSIX di 32 MiB e trasferisce il descrittore sul socket della sessione. Le notifiche e le richieste ordinarie mantengono lo stesso ordine. Il renderer valida intestazione e dimensioni, acquisisce una copia privata del messaggio e rende riutilizzabile lo spazio. In assenza della capacità, con una richiesta troppo grande o con l'anello pieno resta disponibile il trasporto sul socket. Per un confronto diagnostico, `READY_NATIVE_RING=0` disabilita la memoria condivisa.

Il [lettore](../Engine/NativeGames/src/intake.rs) rilascia lo spazio dell'anello dopo aver copiato il contenuto della richiesta. La coda FIFO ammette fino a 32 richieste e 32 MiB, incluse la lettura e l'esecuzione in corso. Una richiesta più grande ammessa dal protocollo procede da sola. Il lettore conserva fino a 8 MiB di buffer da riutilizzare. Se il thread non può partire o il client usa il solo protocollo precedente, il renderer mantiene la lettura diretta.

Quando altre richieste sono già in lavorazione, il lettore può interrogare Vulkan in anticipo sui requisiti di memoria di una texture. Il renderer ricontrolla il descrittore e conserva la responsabilità delle prenotazioni, dell'assegnazione degli indici e delle risposte. Le scritture, i rilasci e gli invii differibili pubblicati sull'anello non aspettano la risposta. Il primo errore di un'operazione senza risposta blocca le operazioni dipendenti. Le chiamate con risultato continuano a ricevere le risposte in ordine, mentre altri thread possono inviare richieste. Il frontend prepara in parallelo i dati dei buffer distinti e conserva i riferimenti fino alla conferma.

In modalità asincrona il renderer restituisce gli esiti delle esecuzioni in ordine su un canale eventi. La creazione delle pipeline può proseguire su thread dedicati. Il percorso differito precedente mantiene il limite di quattro ricevute FIFO. Le richieste di creazione negli heap attendono ancora una risposta con l'allocazione effettiva. Letture CPU, eventi, presentazioni e riuso delle risorse conservano i punti di sincronizzazione. La finestra eGPU negozia fino a tre drawable, configurabili all'avvio con `READY_HOSTED_FRAMES_IN_FLIGHT=1`, `2` o `3`. PyroWave usa tre slot e separa l'invio della codifica dalla raccolta dei pacchetti. Il percorso Metal nativo sulla GPU Apple mantiene la configurazione precedente.

Il laboratorio abilita le copie in VRAM con `--env READY_NATIVE_TWIN=1`. I buffer idonei mantengono una vista condivisa con la CPU e una copia locale sulla scheda. Ready segue le scritture sulle pagine del Mac e confronta i byte delle pagine scritte di frequente. Il runtime può anticipare i trasferimenti indipendenti. Le copie che dipendono da scritture GPU precedenti restano ordinate sulla coda grafica.

Su RADV, quando sono disponibili il percorso di copia anticipata e le capacità Vulkan necessarie, il runtime seleziona un buffer dei descrittori nella memoria della scheda. Sugli altri dispositivi la selezione automatica conserva i descriptor set. Nel [laboratorio](../Tests/NativeLab/README.md) si possono confrontare `--descriptors sets` e `--descriptors buffer` con `--client descriptors`. Controllare il valore effettivo di `descriptor_buffer` e la verifica dei pixel. Il raggruppamento dei comandi di copia usa gli intervalli di memoria interessati e conserva le barriere quando non si può dimostrare l'indipendenza.

### Coda delle copie su AMD

Il runtime copia in anticipo i dati letti dagli shader su una coda separata da quella grafica, e preferisce una coda di solo trasferimento. RADV ha questa coda ma la nasconde, salvo per le applicazioni che Mesa elenca. Sulla Vega 64 Ready la chiede con l'opzione `RADV_EXPERIMENTAL=transfer_queue`, prima di caricare il driver, solo per i giochi Metal nativi ([ReadyNativeCopyQueue.h](../Engine/NativeGames/ReadyNativeCopyQueue.h)). Il driver non cambia. `READY_AMD_COPY_QUEUE`, `1` o `0`, sceglie per qualsiasi scheda AMD. Un valore di `RADV_EXPERIMENTAL` scelto dall'utente resta. Le misure sono nella [pagina dei risultati](NATIVE_GAME_RESULTS.md#copie-con-il-motore-dedicato-della-vega).

### Riuso delle associazioni dei buffer

Per il calcolo il runtime conserva, entro la vita del singolo command buffer, le ultime due versioni dei descrittori del gruppo 0. Un confronto rapido elimina le richieste sicuramente diverse. Prima di riusare la versione precedente il runtime verifica dimensione, layout e tutti i descrittori, poi ripete il binding quando necessario. Il percorso funziona sia con i descriptor set sia con i descriptor buffer. Le risorse restano associate al command buffer fino al ritiro.

Con i descriptor buffer, il renderer conserva anche gli ultimi due descrittori codificati per posizione. Il confronto include tipo, buffer, indirizzo effettivo e lunghezza. In caso di corrispondenza copia i byte conservati nella nuova posizione dell'anello. Evita la chiamata di codifica a Vulkan, ma il volume scritto nell'anello resta invariato. La cache appartiene al singolo command buffer e non si attiva per rappresentazioni che superano 64 byte.

Una sequenza di sole copie o riempimenti di buffer alla fine del segmento può affidare la propria dipendenza finale alla barriera che chiude già il segmento. La prima barriera e le dipendenze interne restano al loro posto. Le transizioni di immagini, le copie di ritorno, le sincronizzazioni tardive e i segnali che richiedono un ordine separato mantengono il comportamento precedente. Il laboratorio può disattivare il raggruppamento con `--separate-blit-end`.

Le ottimizzazioni si attivano automaticamente nei casi idonei. L'opzione `READY_NATIVE_TWIN=1`, che tiene in VRAM una copia dei buffer condivisi, resta su richiesta anche se vale [fra 7 e 11 FPS](NATIVE_GAME_RESULTS.md#percorso-ordinario-e-copie-in-vram). Se uno shader scrive in un buffer condiviso attraverso un indirizzo GPU, la scrittura resta nella copia e il Mac non la vede. Un gioco che legge quei risultati riceverebbe dati vecchi. Le copie possono diventare automatiche solo dopo che ogni scrittura di questo tipo torna al Mac.

### Interpretare i tempi

Per distinguere le attese CPU dal lavoro GPU, associare la riga 36 del profiler alla riga 48 mediante il numero di invio. La prima va dall'inizio del commit alla notifica di completamento. La seconda misura l'esecuzione sul dispositivo quando i due orologi sono calibrati. Anche dopo l'inizio del commit il runtime può trattenere più comandi per inviarli insieme. Negli intervalli tra le righe 48 possono essere in corso copie o codifiche. Nella riga 26 la durata GPU della codifica è il secondo valore dopo i due timestamp. La durata tra i timestamp include il lavoro precedente in coda. Sommare le attese dei thread al tempo di esecuzione GPU conterebbe più volte il lavoro simultaneo.

## Profiler dei giochi nativi

La registrazione è disattivata per impostazione predefinita. Con Ready chiusa, crea una cartella privata nuova per ogni prova ed esportala al processo di Ready. Dalla radice del repository, con le variabili `APP` e `TRACE` impostate ai percorsi assoluti del bundle e della nuova cartella, usa questi comandi.

```sh
python3 Scripts/native_profile.py init "$TRACE"
open --env "READY_NATIVE_PROFILE_DIR=$TRACE" "$APP"
```

Durante la stessa sessione puoi sospendere e riprendere la registrazione. Il cambio è rilevato al successivo punto di misura, con un controllo ogni 100 ms circa per componente. Per spegnere completamente il profiler, riapri Ready senza la variabile. Il profiler non chiude il gioco. Il parametro `--seconds` seleziona la finestra nell'analisi dei dati.

```sh
python3 Scripts/native_profile.py pause "$TRACE"
python3 Scripts/native_profile.py resume "$TRACE"
python3 Scripts/native_profile.py report "$TRACE" --seconds 20 > "$TRACE/report.json"
```

Il limite della finestra parte dalla ricezione del primo pacchetto PyroWave valido decodificato con successo. Senza `--seconds` il rapporto comprende tutti gli eventi, anche in framebuffer o sul monitor esterno. Usa un solo gioco per directory. I file binari contengono esclusivamente eventi numerici, con un massimo di 128 MiB per flusso. Ogni riga è composta da otto interi a 64 bit little endian, nell'ordine tipo, inizio e fine monotoni in ns, quattro valori specifici dell'evento, thread o zero. I file usano buffer di scrittura. In caso di uscita improvvisa la coda della traccia può essere incompleta. Controlla `streams` per copertura e limiti.

Il rapporto riporta anche intervalli di un secondo. I tempi `union_ms` uniscono gli intervalli sovrapposti della stessa attività, mentre `sum_ms` somma le durate dei chiamanti. Attività diverse possono sovrapporsi. `gpu_timestamp_sum_ms` usa le durate dei comandi completati nel periodo, con gli eventuali tempi GPU precedenti alla finestra. Non misura la percentuale di occupazione della GPU. `received_per_s` misura i pacchetti ricevuti, mentre i timestamp di presentazione positivi sono contati separatamente. Le finestre senza eventi, inclusa un'eventuale pausa, rimangono nel denominatore. Le durate del profiler non sono confrontabili direttamente con quelle di un benchmark eseguito senza strumentazione.


### Profilo dei singoli buffer

Con il profiler attivo, la sezione `buffer_profile` del rapporto associa ogni buffer mappato al suo ID numerico locale e all'eventuale heap. Gli ID sono validi solo nella sessione corrente. Per esaminare gli ultimi dieci secondi di una registrazione di venti secondi usa il comando seguente.

```sh
python3 Scripts/native_profile.py report "$TRACE" --seconds 20 --offset 10 > "$TRACE/last10.json"
```

Per ogni ID sono disponibili la dimensione, la modalità di memoria Metal, le catture, la frequenza dei cambiamenti, la sequenza più lunga senza variazioni e i ruoli osservati nei comandi. I ruoli indicano dove è stato associato il buffer. Una dichiarazione di heap o l'esportazione di un indirizzo non dimostra l'accesso effettivo dello shader. Gli slot si riferiscono a tutto il command buffer, inclusi eventuali segmenti separati da eventi. La modalità Metal descrive ciò che vede il gioco e non la collocazione fisica delle pagine.

- `changed_bytes` conta i byte diversi dalla copia CPU precedente. `prepared_bytes` include anche gli spazi interni agli intervalli uniti. Questi contatori descrivono i dati preparati, senza ricavare il traffico fisico sul cavo. Quando manca una copia iniziale il confronto è ignoto e la preparazione compare in `baseline_unknown`.
- `worker_ms` somma i tempi trascorsi per quel buffer. `scan_ms` isola il controllo delle pagine. `counting_ms` quantifica il tempo dei confronti aggiuntivi usati per contare i singoli byte. Le durate di thread paralleli possono sovrapporsi.
- `last_finished` conta le catture complete in cui il buffer ha terminato per ultimo. `final_tail_ms` misura la porzione finale di questa lavorazione dopo la conclusione delle altre. Non è una previsione di accelerazione.
- Gli eventi 40–42 descrivono identità, modifiche e scansione. Il 43 collega lavori paralleli e comando. Il 44 registra binding e destinazioni dichiarate. Il 45 isola il costo del conteggio esatto. Le catture sono attribuite in base all'inizio di ogni lavoro. Il rapporto evidenzia dati incompleti ai bordi e file che hanno raggiunto il limite. Nessun dato del buffer, indirizzo GPU o nome del gioco è copiato nel tracciato.

Esegui `python3 Tests/NativeBench/test_buffer_profile.py "$scratch"` per verificare le misure con il trasporto simulato.

## Renderer nel processo del gioco

`ReadyNativeLocal.dylib` è il renderer del processo separato dietro una coda invece che dietro un socket. Lo apre la libreria che Ready inserisce nel gioco quando `READY_NATIVE_LOCAL=1`. Il gioco non collega nulla di Ready. L'avvio avviene nel costruttore della libreria inserita, prima di qualunque codice del gioco. Le variabili di Ready vengono lette e tolte in quel momento, e i processi avviati dal gioco non le ereditano. Se il renderer non parte, il lancio termina con un messaggio: un gioco già avviato non può cambiare percorso.

Un invio consegna i comandi e i dati in linea al thread del renderer senza copiarli. Il renderer restituisce i due buffer dopo la codifica. Le creazioni si risolvono sul thread che le chiede e aspettano il proprio turno solo se serve lo spazio di rilasci ancora in coda. Completamenti, pacchetti PyroWave e perdita del dispositivo arrivano con chiamate dirette. I buffer condivisi sono la memoria mappata del runtime.

Un errore interno del renderer diventa un dispositivo perso e non attraversa il confine con il codice Objective-C. All'uscita il lavoro della scheda viene fermato prima che le librerie si chiudano. Se il processo viene terminato, è il processo proprietario della scheda a riprendere ciò che aveva concesso.

### Compatibilità ARM64

I driver Linux usano x18 come un registro qualunque. Un processo macOS moderno lo perde a ogni interruzione, e il cambio temporaneo di ABI offerto dal sistema non basta: il valore può sparire alla ripresa del thread. La firma di un gioco inoltre non prevede codice creato durante l'esecuzione. Per questo ogni libreria ELF del driver viene tradotta prima dell'avvio in una libreria Mach-O firmata in locale. I file originali non cambiano.

`ready-elf-aot`, in `Engine/NativeGames/aot`, esegue la traduzione:

- **Istruzioni.** Il valore di x18 passa in un registro libero quando ne esiste uno per tutta la sua vita, senza alcun costo. Negli altri casi le istruzioni vanno in sequenze fuori linea, che tengono il valore in uno spazio di memoria del thread. Anche le letture di `TPIDR_EL0` vengono convertite.
- **Verifica.** Ogni funzione cambiata viene confrontata con l'originale da un controllo separato, che non conosce le scelte del traduttore. Un'istruzione sconosciuta o una differenza interrompono la traduzione.
- **Indirizzi.** Codice e dati mantengono gli stessi indirizzi relativi. Le relocazioni, i dati per thread e gli inizializzatori restano compito del loader di `Engine/Backend/src/nvml_elf_probe.c`.
- **Cache.** `prepare` scrive le librerie in una cartella privata, con un elenco che lega ogni file originale alla sua traduzione tramite SHA-256. Un driver già tradotto richiede pochi millisecondi. `verify` ripete il confronto su una libreria pronta.

`ReadyModernGPUClient.dylib` carica queste librerie con `dlopen`. Non cambia l'ABI del thread, non crea codice e non modifica i permessi delle pagine di codice. Richiede macOS 14.4. Un gioco con la vecchia ABI, che conserva x18, non ha bisogno della traduzione e usa `ReadyGPUClient.dylib`. Ready sceglie in base all'ABI del processo, senza regole per singoli giochi o schede.

I test del traduttore sono in `Engine/NativeGames/aot/tests`, quelli del caricamento in `Engine/Backend/tests/test_elf_aot.py`. Le prove sul percorso completo sono descritte nel [laboratorio](../Tests/NativeLab/README.md).

### Ammissione del gioco

Il gioco parte come sempre, dall'host di sessione di Ready. Il servizio che possiede la scheda resta un processo separato e apre una porta per un solo visitatore, valida tre minuti. Prima di rispondere verifica l'esecuzione che si presenta: utente, percorso, hash del codice in memoria, validità della firma e processo che l'ha avviata. Il gioco verifica a sua volta il servizio. Ready considera iniziata la sessione soltanto se il PID ammesso è quello avviato dall'host. I dettagli sono nella [documentazione del servizio](SHARED_LKL.md).

### Scelta del percorso

Il renderer nel processo del gioco è il percorso ordinario di ogni titolo Metal ARM64 su una scheda esterna. Ready passa al renderer separato in due casi:

- **La preparazione non riesce.** Manca un componente, la traduzione del driver si interrompe, macOS è precedente a 14.4 e il titolo la richiede, oppure il servizio della scheda non apre la porta per il gioco. Il gioco non è ancora partito e il cambio avviene nello stesso avvio. Dopo una traduzione non riuscita Ready non la ritenta fino alla propria chiusura.
- **Il gioco è partito senza arrivare a disegnare.** Il servizio non lo ammette, il renderer non si apre, oppure il gioco termina con un errore prima della prima immagine. Il lancio si chiude con un messaggio. Fino alla chiusura di Ready, gli avvii successivi dello stesso titolo e profilo usano il renderer separato.

Un errore della scheda o del suo servizio non cambia percorso: Ready lo riporta e non avvia la scheda una seconda volta.

| Richiesta esplicita | Effetto |
| --- | --- |
| `READY_NATIVE_IN_PROCESS=1` o `--native-in-process` | Solo nel processo del gioco. Se non è possibile, l'avvio termina con un errore. Serve per prove e misure. |
| `READY_NATIVE_IN_PROCESS=0` o `--native-separate` | Renderer separato. |

Il registro riporta `READY_NATIVE_TITLE separate=` con la causa quando Ready cambia percorso, e la ricevuta della sessione indica `metalExecution` uguale a `in-process` o `renderer-process`.
