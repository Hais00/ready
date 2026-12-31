### Analisi offline delle tracce

### Trasferimenti fra RAM del Mac e scheda esterna

La sezione `memory_transfer_and_host_sync` separa i byte logici degli aggiornamenti dai tempi trascorsi sul processore. Le righe 49, 50 e 52 osservano in tre punti diversi parte degli stessi dati. La riga 49 descrive le modifiche raccolte dal client. La 50 separa le copie ordinate sulla coda grafica da quelle affidate alla coda anticipata. La 52 contiene le copie anticipate effettivamente registrate dal runtime dopo il raggruppamento, compresi i parametri del renderer. Non sommare i byte anticipati in 50 a quelli in 52. Le righe 27 e 1 osservano il pacchetto compresso prima e dopo il ritorno al Mac. Non contarlo due volte.

Il valore `batches_incomplete_at_consumer_submission` conta i lotti che risultano ancora in corso al controllo sulla CPU, prima dell'invio sulla coda principale. Il semaforo può essere già soddisfatto quando la GPU raggiunge quel punto. I tempi `host_elapsed` includono esecuzione concorrente, attese e ritardi di pianificazione. La durata di una richiesta sincrona sul canale del processore non misura un blocco della GPU.

Per sondare l'attesa sulla coda grafica usa una sessione dedicata con `--transfer-clock`, disattivato per impostazione predefinita. Il seguente esempio usa la RTX. Per la Vega sostituisci `nvidia` con `amd`.

```sh
./lab benchmark --local-renderer --card nvidia --local-trace --no-detail --env READY_NATIVE_TWIN=1 --inplace --submit-clock --transfer-clock
python3 analyze_run.py Results/PROVA --segment 45 55
```

Il runtime seleziona un lotto anticipato ogni 32 sulla coda separata. Registra due timestamp di controllo sulla coda principale prima dell'attesa esistente e uno dopo. I comandi diagnostici si aggiungono alla stessa chiamata Vulkan e non introducono altre dipendenze. I risultati si leggono dopo la conferma di avanzamento della coda principale. Le operazioni restano disponibili anche senza la sonda, per esempio se il dispositivo usa una sola coda.

La riga 80 contiene gli istanti CPU di invio della copia e del lavoro principale, il valore del semaforo, i byte logici e le due durate GPU. La sezione `transfer_clock` raggruppa i campioni per invio principale. Per ogni coppia sottrae il controllo dalla durata attorno all'attesa, conservando il segno. Il risultato include il costo di pianificazione delle operazioni diagnostiche. Valori vicini a zero o negativi non permettono di risolvere un'attesa positiva. La sonda non misura gli stalli interni agli shader né il tempo di inattività di tutti i motori della scheda.

La riga 81 conta i campioni consegnati, persi o rifiutati per intervallo di raccolta. Un campione può arrivare nell'intervallo successivo. Il rapporto esclude gli intervalli parziali o sovrapposti dai totali di copertura. Non moltiplicare il tempo campionato per 32 per ottenere un presunto totale delle attese.

Per le stime PCIe usa una prova separata con `--pcie`. Il campionamento può perturbare il carico. Sulla Vega il contatore di ricezione non rappresenta il volume delle letture della memoria del Mac, come documentato nelle [note OpenPCI](../../Docs/OPENPCI.md). Le letture dirette degli shader possono generare traffico senza una copia esplicita nella traccia.

### Contatori del renderer

Con `--inplace` il renderer legge quattro contatori alla presentazione, a distanza di almeno 750 ms. La riga 78 contiene le variazioni delle barriere terminali assorbite, dei riusi del penultimo gruppo di descrittori, delle scritture dei descrittori e dei dispatch che usano il gruppo di buffer. La prima lettura stabilisce il riferimento. Le letture dei singoli contatori sono atomiche ma possono avvenire in istanti leggermente diversi.

Il rapporto somma solo gli intervalli completi dentro la finestra richiesta. Esclude gli intervalli sovrapposti, indica la durata coperta e lascia i totali assenti se mancano misure valide. Per i client fuori schermo privi di presentazioni usa `--surfaces` e verifica i contatori di fine sessione.

La riga 79 conta le singole posizioni scritte nei descriptor buffer e le codifiche evitate grazie alla cache. L'analizzatore richiede una sola riga 79 valida per lo stesso intervallo della riga 78. Con i descriptor set tradizionali entrambi i contatori sono zero.

La sezione `gpu_work_mix` associa il lavoro registrato al relativo intervallo GPU calibrato. Le righe 30 e 37 devono avere gli stessi tempi e lo stesso numero di record. All'interno della richiesta di invio deve esserci un solo commit compatibile. Il numero di serie collega il commit all'esecuzione sulla GPU. Le richieste ambigue e quelle suddivise dalla diagnostica restano escluse e sono conteggiate in `rejected_by_request_start`.

Le categorie principali separano disegno, calcolo, comandi misti, passaggi senza disegni e gruppi senza passaggi né dispatch. Le due viste `at_least_64_dispatches` e `gpu_under_50_us` selezionano sottoinsiemi di queste categorie. Evita di sommarle al totale. I valori GPU comprendono le attese interne. Un comando senza disegni può comunque trasferire dati indispensabili.

Per la ricezione separata, `renderer_intake_fifo_valid` conferma che i timestamp e la sequenza delle richieste sono coerenti. Il valore `null` indica che la traccia non contiene eventi di coda. Se la verifica fallisce, l'analizzatore evita di attribuire le attese a singole richieste.

| Riga | Intervallo misurato |
| --- | --- |
| 23 | Attesa del primo byte sul lettore |
| 24 | Lettura e copia, compresa l'eventuale attesa di spazio in coda |
| 64 | Dalla pubblicazione in coda all'ingresso nel renderer |
| 21 | Esecuzione della richiesta sul renderer |
| 65 | Interrogazione anticipata dei requisiti di memoria della texture |

La profondità della coda comprende la richiesta appena pubblicata ed esclude quella in esecuzione. Il tempo della riga 65 può sovrapporsi a quello della riga 21 di una richiesta precedente. Per le allocazioni, `payload_and_pre_handler` comprende già la lettura, l'intervallo fino alla pubblicazione e l'attesa in coda. Confronta il tempo complessivo del chiamante per verificare se anticipare la lettura abbia effettivamente accelerato la risposta.

Dalla radice del repository, passa il percorso relativo di una prova completata. Il comando usa Python 3.11 e restituisce un riepilogo JSON con misure aggregate. Puoi ripetere `--segment` per esaminare più intervalli della stessa prova.

```sh
python3 Tests/NativeLab/analyze_run.py LAB/Results/PROVA --segment 10 20
```

Quando il renderer è nel processo del gioco, le tracce `renderer-`, `transport-`, `metal-` e `drawable-` hanno lo stesso numero di processo. La riga 93 misura una creazione risolta sul thread che la chiede e la 94 una consegna, dall'invio alla fine della codifica. La 95 riporta i byte copiati, restituiti e prestati e l'attesa di spazio nella coda. La 96 riporta il tempo CPU speso dal thread del gioco nel commit ed esiste su entrambi i percorsi. I campi sono descritti in `Tests/NativeBench/README.md`. Una riga 93 con il terzo valore uguale a 1 corrisponde anche a una riga 21. Non sommarle.

I secondi sono relativi all’inizio dell’intervallo misurato nel rapporto della prova. In assenza di un rapporto, il comando usa l’intervallo coperto dalle tracce disponibili. Le tracce con righe mancanti, segmenti mancanti o un writer del renderer ancora attivo vengono rifiutate.

- La copertura GPU è l’unione degli intervalli calibrati dei comandi. Le lacune indicano tempo senza un intervallo calibrato, che può includere copie, presentazioni e lavoro su code non rilevate. Un intervallo calibrato può includere attese interne al comando. L’assenza di un tentativo di `commit` asincrono registrato durante una lacuna non dimostra che la coda fosse vuota.
- Per una lacuna tra due intervalli, il comando confronta il primo seriale GPU successivo con l’inizio del relativo `commit` sul renderer. Se è disponibile il timestamp di ritorno dell’invio Vulkan dell’ultimo segmento, mostra anche il tempo prima e dopo quel ritorno. Il ritorno è un timestamp CPU, quindi la GPU può aver già iniziato. Le lacune senza una corrispondenza univoca o con un `commit` successivo all’inizio GPU sono indicate a parte.
- Per le chiamate sincrone di allocazione, riporta l’attesa del lock di invio, il tempo fino al primo byte ricevuto, la lettura del payload e il tempo prima dell’handler, l’intervallo attorno all’handler e il tempo fino alla risposta. Abbina le chiamate in ordine FIFO soltanto quando coincidono operazione, dimensione e modalità di trasporto e quando i timestamp sono coerenti. La somma include le attese contemporanee di più chiamanti. L’unione le conta una volta sola. L’intervallo dell’handler è tempo trascorso sul percorso del renderer e può includere attese o attività del profiler.

### Campionamento GPU dentro lo stesso command buffer

`--inplace` campiona i gruppi con almeno 64 dispatch usando timestamp all’interno del command buffer originale. Non si può combinare con `--encoders`, `--dispatches` o `--libraries`. Per una verifica del percorso con disegni, una catena di dispatch dipendenti e una copia finale, usa il caso pubblico `bytes` nel lab privato già preparato.

```sh
./lab nvidia --client flow --inplace -- --require-ready --scenario bytes --frames 120
```

Per eseguire lo stesso caso sulla Vega, usa `./lab vega` con gli stessi argomenti. Conserva una prova con le stesse impostazioni senza `--inplace` per confrontare il costo della strumentazione.

Nel JSON di `analyze_run.py`, `inplace_gpu_ranges` assegna ciascun campione alla finestra in cui inizia il suo intervallo GPU calibrato. Le durate interne sono relative al primo marcatore e appartengono per intero a quella finestra. Il riepilogo per tipo e posizione mostra durate, disegni, dispatch e contatori delle barriere. I tratti fra segmenti restano separati perché possono includere attese di coda. La sezione di copertura distingue i marcatori accorpati da quelli richiesti ma omessi. L’analizzatore scarta campioni incompleti o incoerenti e non estende le misure ai gruppi non campionati.

Quando copie anticipate cambiano l’ordine fisico rispetto all’encoder logico, il tratto appare in `reordered`, oppure in `reordered_cross_segment` se attraversa anche due segmenti. Queste categorie riportano durata e numero di tratti. Le operazioni e le cause delle barriere restano fuori dai totali attribuiti per tipo.

Quando manca il marcatore finale, `incomplete_prefix` riporta la parte osservata e distingue i campioni senza alcun tratto valido. Questi tratti non entrano nei totali per tipo né nelle distribuzioni delle coppie di barriere. La loro durata GPU calibrata complessiva resta in un gruppo separato.

Per i gruppi da almeno 64 dispatch, confronta le durate GPU calibrate dei gruppi campionati, non campionati e con campionamento fallito. Differenze fra queste distribuzioni indicano che il campione può essere poco rappresentativo. Le coppie valide riportano le distribuzioni del controllo, dell’intervallo attorno alla barriera e della differenza appaiata. La differenza misura quella parentesi temporale. Parte dell’attesa alla fase di destinazione può manifestarsi nel dispatch successivo.

## Tempi GPU per pipeline

Per una prova separata di profilazione aggiungi `--pipeline-times` alla riga di comando del benchmark. Funziona anche con i client fuori schermo sulle schede esterne. Esegui `--inplace` in una prova distinta. Il laboratorio esclude la combinazione con `--encoders`, `--dispatches` o `--libraries`. Le statistiche statiche di compilazione richieste da `--pipeline-stats` rimangono indipendenti.

```sh
./lab benchmark --local-renderer --card amd --local-trace --no-detail --env READY_NATIVE_TWIN=1 --submit-clock --pipeline-times
./lab benchmark --local-renderer --card nvidia --local-trace --no-detail --env READY_NATIVE_TWIN=1 --submit-clock --pipeline-times
```

Per ogni blocco di 32 invii asincroni il renderer seleziona una posizione pseudocasuale. Nell'invio selezionato sceglie al massimo un comando diretto. I due timestamp Vulkan a fine pipeline racchiudono il comando nel command buffer originale. La raccolta avviene dopo il completamento, senza attendere i risultati GPU. La misura può includere lavoro sovrapposto o dipendenze precedenti, anche quando il comando selezionato termina quasi subito. Un disegno viene attribuito alla pipeline grafica completa. Non è possibile separare con questa misura gli stadi di vertice e frammento.

Il campo `pipeline_gpu_samples` di ogni finestra distingue invii selezionati, operazioni dirette e indirette, campioni validi ed esclusioni. I record 88, 89 e 90 sono collegati dal numero di invio. L'analizzatore scarta abbinamenti incompleti o ambigui e ordina i risultati di ogni categoria pesando i tempi misurati per il numero dei candidati diretti dell'invio. Questo peso corregge la diversa probabilità di selezione all'interno di un invio. I campioni mancanti possono comunque introdurre una distorsione. Per ogni posizione considera anche il numero di osservazioni, la mediana e il p95. Un singolo campione lungo può spostare la classifica. Il totale pesato serve per ordinare le pipeline e non rappresenta millisecondi per fotogramma. Gli identificativi numerici valgono solo nella singola esecuzione.

## Riuso dei descrittori e dei binding

I record 86 e 87 separano il riuso delle versioni dei descrittori e le cause di riscrittura del gruppo 0. La causa confronta la nuova richiesta con l'ultima versione selezionata. Il contatore delle versioni meno recenti esclude quella immediatamente precedente. I dispatch senza gruppo 0 hanno un conteggio a parte. I record 79 distinguono le posizioni scritte dalle serializzazioni evitate sul percorso con descriptor buffer.

Il record 91 riporta gli offset di indice riutilizzati evitando un nuovo binding, le cancellazioni identiche evitate, le barriere finali accorpate e le continuazioni di rendering. Una barriera accorpata mantiene la transizione necessaria. L'analizzatore associa i contatori agli intervalli dei record 78 e distingue gli intervalli completi da quelli parziali, duplicati o incoerenti. I contatori indicano quante volte un percorso è stato utilizzato. Per misurarne il beneficio serve un confronto a parità di carico.

## Variante sperimentale per i buffer costanti

L'opzione facoltativa `--storage-constant-views` seleziona per i nuovi kernel di calcolo il percorso con storage buffer e offset separato anche sui dispositivi che consentono viste uniformi. Le funzioni precompilate conservano i propri binding. Se il dispositivo non supporta le viste uniformi la selezione non cambia. La variante usa una cache separata quando attiva. Per confrontarla con la configurazione predefinita occorre riscaldare le due cache separatamente e verificare sia le riscritture dei descrittori sia il tempo GPU.

## Statistiche degli eseguibili Vulkan

Aggiungi `--pipeline-stats` a una prova su scheda esterna, ad esempio `./lab vega --pipeline-stats` o `./lab nvidia --pipeline-stats`. È disponibile anche in `./lab benchmark`. Usa una prova separata senza questa opzione per misurare gli FPS. La cattura può alterare compilazione e cache. Il renderer evita di salvare la cache delle pipeline diagnostiche nel percorso normale.

Il rapporto `renderer_pipeline_executable_statistics` riassume i dati per tipo di pipeline, maschera degli stadi e dimensione del sottogruppo. Le [statistiche Vulkan](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetPipelineExecutableStatisticsKHR.html) descrivono gli eseguibili prodotti dal driver a partire da SPIR-V, specializzazioni e stato della pipeline. Un eseguibile può coprire più stadi. Ogni eseguibile pesa una volta, indipendentemente dal numero di esecuzioni. Le unità e i campi disponibili dipendono dal driver. I campi assenti non valgono zero.

La modalità richiede `VK_KHR_pipeline_executable_properties` e la funzionalità `pipelineExecutableInfo`. Il rapporto distingue supporto, risultati vuoti, errori, omissioni e tentativi ripetuti senza i flag rifiutati. Le pipeline compute compilate tramite il processo ausiliario mantengono le opzioni originali e hanno un contatore separato. Il renderer interroga fino a 4.096 pipeline finali, con limiti di 64 eseguibili per pipeline e 128 statistiche per eseguibile. Registra fino a 8.192 eseguibili e 158.000 righe di dettaglio, omettendo una pipeline intera se non entra.

Per compute ordinario e grafica monolitica Ready cerca tra le [rappresentazioni interne](https://docs.vulkan.org/refpages/latest/refpages/source/VkPipelineExecutableInternalRepresentationKHR.html) il testo `Assembly` con descrizione `Final Assembly` su RADV o un nome SASS riconosciuto su NVIDIA. Per la grafica collegata da librerie raccoglie solo le statistiche numeriche. Il conteggio in memoria ammette 512 KiB per testo, 64 MiB totali e 2.048 interrogazioni. Il profilo registra solo numeri, senza nomi di shader, hash, bytecode, binari o disassemblati. I valori `Local Memory Size` oltre 4 GiB vengono esclusi e contati separatamente.

I record 82 descrivono lo stato, 83 gli eseguibili, 84 le statistiche e 85 l'esito della lettura della disassemblazione. Gli ordinali hanno validità locale alla sessione.

| Codice | Valore |
|---|---|
| 1–2 | Istruzioni, byte di codice |
| 3–6 | Registri scalari, registri vettoriali, spill scalari, spill vettoriali |
| 7–9 | Byte LDS, byte di scratch per wave, massimo numero di wave riportato |
| 10–12 | Registri per thread, byte di memoria locale, massimo numero di thread |
| 13 | Sottogruppi per SIMD |
| 14–19 | VALU, SALU, VMEM, SMEM, branch, copie |
| 20–23 | Clausole VMEM, clausole SMEM, SGPR prima dello scheduling, VGPR prima dello scheduling |
| 24–25 | Stime statiche di latenza e throughput inverso del compilatore |
| 26–34 | Righe di istruzioni native riconosciute, ALU vettoriali/generali, ALU scalari/uniformi, memoria, controllo, sincronizzazione, texture/immagini, export, altre |

Le classi 27–34 sono disgiunte. L'analizzatore scarta gli insiemi incompleti o con somma diversa dal valore 26. Il conteggio copre i mnemonici riconosciuti nel formato del driver. Un'istruzione di attesa nel testo non indica quanti cicli la GPU abbia trascorso bloccata.
