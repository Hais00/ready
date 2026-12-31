<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Verifica dei giochi Metal nativi

Misure del 29 dicembre 2026 su Mac Apple M4 e Radeon RX Vega 64 collegata al box Thunderbolt. Il client Ready ha aperto il dispositivo PCI AMD 1002:687f, RADV, Vulkan 1.4.363. I benchmark usano un eseguibile ARM64 sintetico. Le prestazioni dipendono dal carico di prova e dal percorso scelto.

## Ritorno alla finestra Mac

La [prova dinamica](../Tests/NativeHosted/README.md) muove una scacchiera con gradienti usando Metal. L'host nascosto di Ready registra le presentazioni accettate e confronta 35 posizioni per fotogramma. Ogni esecuzione comprende 16 fotogrammi di riscaldamento e 96 misurati. I tempi partono dopo l'acquisizione del drawable e terminano alla conferma del present nell'host. La finestra nascosta non misura la scansione del pannello fisico.

| Render e ritorno | Risoluzione | Presentazioni/s | Mediana, ms | p95, ms | Errore RGB massimo su 255 |
| --- | --- | ---: | ---: | ---: | ---: |
| M4, Metal locale | 1280 × 720 | 120,90 | 7,879 | 9,678 | 0 |
| Vega, framebuffer | 1280 × 720 | 120,52 | 8,468 | 9,171 | 0 |
| Vega, PyroWave | 1280 × 720 | 120,22 | 8,184 | 9,188 | 1 |
| M4, Metal locale | 1920 × 1080 | 121,09 | 7,712 | 9,138 | 0 |
| Vega, framebuffer | 1920 × 1080 | 104,34 | 19,032 | 20,172 | 0 |
| Vega, PyroWave | 1920 × 1080 | 120,64 | 7,806 | 9,255 | 1 |

La prova prolungata a 720p ha misurato 600 fotogrammi dopo 16 di riscaldamento. Il framebuffer ha raggiunto 119,68 presentazioni/s, PyroWave 119,91. Per ciascun percorso l'host ha verificato 21.560 campioni. Durante la stessa sessione PyroWave la configurazione è passata da 880 Mbps a 4:2:0 a 1.550 Mbps a 4:4:4, quindi ad Auto (225 Mbps a 4:2:0 per quel formato) e infine a 890 Mbps a 4:4:4. La macchina ha accettato tutte e quattro le configurazioni e tutti i 616 fotogrammi. Il payload compresso è stato di 44.478.896 byte. Le sole righe BGRA corrispondenti occupano 2.270.822.400 byte. Il volume dei pacchetti dipende dall'immagine e misura i dati consegnati dal renderer, esclusi i costi del protocollo e le altre transazioni sul bus.

## Monitor della Vega

Il servizio ha pilotato l'uscita DisplayPort a 3840 × 2160 e 119,993 Hz. La texture era 1920 × 1080. Ready ha effettuato il ridimensionamento sulla scheda e ha restituito al Mac soltanto la conferma. In circa 2,4 secondi il client ha consegnato 258 fotogrammi e l'owner ha confermato 258 cambi di buffer. La media tra il primo e l'ultimo timestamp di flip è stata **108,338 FPS**. Il contatore di sincronizzazione del servizio ha registrato quattro scadenze mancate e nessuno strappo. Non sono stati trasferiti pixel al framebuffer del Mac. Il servizio si è chiuso con zero client attivi e senza quarantena.

## Calcolo e disegno isolati

La [prova senza presentazione](../Tests/NativeBench/README.md) usa un carico FP32 derivato da [metal-gpu-bench](https://github.com/fangde/metal-gpu-bench/tree/3dbd0a232f5ad12c97daccf5d08f83a7a16b1828) e gli shader locali di [triangle-rendering-benchmarks](https://github.com/ctsilva/triangle-rendering-benchmarks/tree/37a702cf264bbd6764dfc5f717a5bd5bfeff4921). La CLI e le misure sono di Ready. Gli input FP32 sono limitati per consentire il confronto con un riferimento scalare. Sono mediane di 31 ripetizioni dopo due di riscaldamento, eseguite durante lo sviluppo del client.

| Metrica | Apple M4 | Vega 64 |
| --- | ---: | ---: |
| Kernel FP32, tempo GPU | 7,502 ms | 1,952 ms |
| Kernel FP32, throughput GPU | 2,29 TFLOPS | 8,80 TFLOPS |
| 32.768 triangoli, 1080p, tempo complessivo | 0,362 ms | 0,242 ms |
| Stesso disegno con rilettura completa | 0,454 ms | 9,135 ms |

Il kernel ha eseguito 262.144 thread e 4.096 iterazioni. L'errore relativo massimo osservato è stato inferiore a 3 × 10⁻⁷. Il test aggiuntivo di sampler, coordinate dei vertici, profondità e blending ha restituito i 4.096 pixel attesi sia con una libreria precompilata sia con sorgente MSL. L'estensione successiva a mipmap, array e formati BC è stata verificata sul Mac e con il protocollo simulato. Non è stata riprovata sulla scheda esterna.

## MetalBench su Apple M4

[MetalBench ARM64](../Tests/MetalBench/README.md) è stato compilato da sorgenti MIT alla revisione `c7143a06ca1d0772bc54498295797f4f4b0278b2`, con firma di sviluppo, Hardened Runtime e i due entitlement di test. Nella prova del launcher la scena Glass è stata visualizzata dentro la finestra di Ready, con il processo ospitato in modalità accessoria e zero finestre proprie sullo schermo.

Un secondo test ha eseguito il gioco di prova in un host nascosto attraverso la libreria di Ready, il traduttore e il driver Vulkan Apple KosmicKrisp. Sono arrivati 17 fotogrammi diversi da 1280 × 720, con 320 punti campionati per fotogramma, canale alfa opaco e terminazione normale. L'eseguibile di prova è separato dal percorso Apple di produzione, che usa Metal direttamente.

Il confronto a carico fisso usa lo stesso file `default.metallib`, tempo 0,25 s, un raggio per pixel, un riscaldamento e tre ripetizioni. I tempi sono mediane misurate sul Mac, incluse le sincronizzazioni e con la copia finale esclusa. I valori Vulkan mancano dei timestamp GPU. La colonna Vulkan comprende anche il percorso di ritorno da Vulkan verso la GPU Apple.

| Scena a 1280 × 720 | Metal nativo | Traduzione e Vulkan su M4 | Errore medio RGB su 255 | Errore medio per blocchi di 80 × 80 |
| --- | ---: | ---: | ---: | ---: |
| Glass | 8,42 ms | 12,87 ms | 1,255 | 0,112 |
| Forest, 32 strisce più visualizzazione | 612,36 ms | 810,28 ms | 3,298 | 0,623 |

In entrambe le immagini sono stati confrontati tutti i 921.600 pixel. L'alfa coincide. Il massimo errore su un singolo canale RGB raggiunge 255, quindi le immagini non sono identiche. Il confronto per blocchi misura le differenze spaziali in un'immagine rumorosa. Questi tempi dipendono anche dal doppio passaggio attraverso le API e non misurano il costo della traduzione su una scheda AMD o NVIDIA.

I tre casi `k(0)`, `k(1)` e `displayIntegrated(1)` sono stati compilati per i profili di prova NVIDIA Pascal, NVIDIA RTX 50 e AMD 780M RADV. I nove moduli hanno superato la convalida SPIR-V per Vulkan 1.3. Un secondo checkout pulito con il lockfile della CLI ha prodotto gli stessi nove moduli byte per byte.

## MetalBench sulla Radeon RX Vega 64

Prova del 29 dicembre 2026 con l’eseguibile ARM64 e la libreria Metal delle prove Apple. Ready ha confermato il dispositivo PCI 1002:687f, RADV VEGA10 e Vulkan 1.4.363. Il confronto a carico fisso usa lo stesso shader, la stessa risoluzione e la stessa sequenza di comandi su ciascuna GPU. In Forest un fotogramma comprende tutte le 32 strisce e il passaggio finale.

| Scena | Raggi per pixel | M4 Metal, tempo complessivo | Vega, tempo GPU | Vega, tempo complessivo | Lettura Vega separata | Rapporto M4 / Vega |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Glass | 1 | 8,60 ms | 3,67 ms | 4,29 ms | 6,15 ms | 2,01× |
| Forest | 1 | 612,28 ms | 279,20 ms | 298,80 ms | 4,95 ms | 2,05× |
| Glass | 8 | 58,22 ms | 28,20 ms | 28,56 ms | 4,41 ms | 2,04× |
| Forest | 8 | 4.934,37 ms | 2.061,94 ms | 2.083,66 ms | 4,13 ms | 2,37× |

Mediane di tre campioni dopo il riscaldamento, con una seconda esecuzione della misura Apple a un raggio. I rapporti usano i tempi complessivi senza lettura finale. Il tempo della GPU viene dai timestamp dei comandi. L’applicazione può consegnare un numero di fotogrammi diverso dal reciproco di questi tempi.

| Scena | Raggi per pixel | Errore medio RGB su 255 | Errore sulle medie di blocchi 80 × 80 |
| --- | ---: | ---: | ---: |
| Glass | 1 | 40,529 | 0,656 |
| Forest | 1 | 26,051 | 1,044 |
| Glass | 8 | 53,754 | 0,877 |
| Forest | 8 | 37,637 | 1,378 |

Le ripetizioni sulla stessa GPU hanno restituito impronte identiche. Il confronto con l’M4 nativo mostra differenze per pixel fino a 255, con alfa uguale ovunque. Le immagini del tracciatore stocastico hanno rumore diverso. La somiglianza delle medie locali non dimostra l’equivalenza numerica dei due percorsi.

### Applicazione completa con ritorno al Mac

La scena Glass adatta il numero di raggi a un obiettivo di 30 fotogrammi al secondo. Un host nascosto di Ready ha controllato la firma di sviluppo, il processo collegato e 320 punti per fotogramma prima della presentazione. Dopo i primi 16 fotogrammi ha misurato almeno sei secondi di consegne. Sono misure fuori schermo. La frequenza fisica del monitor resta esclusa.

| Ritorno | Fotogrammi totali | Intervalli misurati | Secondi | Consegne al secondo |
| --- | ---: | ---: | ---: | ---: |
| Framebuffer | 176 | 157 | 6,019 | 26,08 |
| PyroWave | 175 | 156 | 6,031 | 25,87 |

PyroWave ha selezionato 225 Mbit/s, 4:2:0 e un riferimento di 60 Hz. Il renderer ha trasmesso 82.019.148 byte di payload in 175 fotogrammi, il 12,7% dei 645.120.000 byte BGRA per lo stesso numero di fotogrammi. La riduzione riguarda il payload di ritorno. Il traffico complessivo del bus include anche comandi e risorse.

Un primo arresto dell’anteprima ha chiuso il socket durante la consegna dell’ultima risposta. Il renderer ora tratta la chiusura del destinatario come fine sessione dopo il primo invio di comandi confermato. Richieste troncate ed errori del renderer restano errori. In entrambe le ripetizioni il gioco, il renderer e il servizio sono usciti con codice zero. La Vega è stata rilasciata senza client aperti né quarantena.

## Cyberpunk 2077 per macOS 2.51

Il benchmark integrato è stato avviato con `-benchmark` sullo stesso Mac e sulla stessa installazione del gioco. Le tre prove sono partite da copie identiche di `UserSettings.json`. Il gioco indica **Custom** per la combinazione di opzioni, con texture medie e risoluzione nativa 1920 × 1080. I riepiloghi coincidono nei 57 campi che restano escludendo hardware e misure. Ray tracing, path tracing, MetalFX, risoluzione dinamica, upscaling, generazione dei fotogrammi e sincronizzazione verticale erano disattivati.

| Percorso | FPS medi | Frame | Durata misurata | Mediana | P95 |
| --- | ---: | ---: | ---: | ---: | ---: |
| M4, Metal nativo | 31,66 | 2.035 | 64,27 s | 32,64 ms | 53,62 ms |
| Vega 64, Ready 51 con diagnostica | 1,26 | 972 | 768,99 s | 819,86 ms | 1.027,78 ms |
| Vega 64, Ready 52 firmata | 2,17 | 972 | 447,55 s | 463,58 ms | 568,27 ms |

La prova M4 è un avvio nativo diretto. Su Vega, Ready ha aperto il titolo come app locale in un profilo di test e usato il traduttore Metal → Vulkan con il driver RADV e ritorno PyroWave alla finestra Mac. Il gioco ha identificato `RADV VEGA10` con 8 GiB. La prova non copre il launcher Steam, il monitor collegato direttamente alla scheda o una GPU NVIDIA fisica.

Ogni riga corrisponde a un’esecuzione. La media è verificata come numero di frame diviso per la durata del riepilogo. Il conteggio coincide con le righe di `frames.csv`. La mediana e il 95° percentile usano il rango più vicino sul CSV. I frame di avvio e i filmati contati da Ready non fanno parte del calcolo.

Il riferimento 51 aveva la diagnostica temporanea e ha segnalato una sequenza Metal rifiutata in caricamento. La build 52 ha completato la scena senza quel messaggio. Il suo risultato è superiore del 71,8%, ma resta sotto i 3 FPS. Il confronto include l’intero percorso, compresa la presentazione. Non separa il costo di ogni modifica e il tempo di esecuzione dei soli shader.

Tutte e tre le esecuzioni hanno salvato i dati prima di un `SIGABRT` del thread `GameModWorker` durante la chiusura del processo. La stessa firma si presenta sul percorso Apple senza il bridge. L’errore all’uscita resta irrisolto.

La build 53 riutilizza un elenco immutabile delle texture e delle viste di ogni heap privato automatico finché ci sono comandi che lo referenziano. Una nuova allocazione o vista aggiorna la generazione. La [prova CPU](../Tests/NativeBench/README.md#heap-declaration-cost) e i test sintetici sul Mac coprono questa modifica. Le misure del gioco in tabella precedono questa ottimizzazione.

## Benchmark completo del 30 dicembre 2026

Cyberpunk 2077 per macOS, versione 2.51 su M4, in finestra con ritorno PyroWave. La configurazione di riferimento del gioco è personalizzata, a 1920 × 1080 con texture medie, senza ray tracing, upscaling o generazione di fotogrammi. Il laboratorio ha usato una libreria di prova separata, `READY_NATIVE_TWIN=1`, la cache calda e il profiler con `--submit-clock`. Una misura per scheda. Il conteggio indica i fotogrammi distinti ricevuti sul Mac. Non sono disponibili i timestamp di scansione del monitor.

| Scheda | FPS medi | Fotogrammi | GPU media | Tempo medio del frame | p95 | p99 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Radeon RX Vega 64 | 42,83 | 2.757 | 95,73% | 23,35 ms | 36,24 ms | 42,15 ms |
| GeForce RTX 2080 Ti | 53,68 | 3.449 | 86,39% | 18,63 ms | 29,21 ms | 36,18 ms |

Il sensore misura l'occupazione della scheda. Può includere attese e non misura direttamente la frazione di lavoro utile. Entrambe le prove hanno copertura dei sensori del 100%, zero errori del renderer e zero pacchetti ripetuti. Il gioco ha prodotto, il renderer ha codificato e il Mac ha ricevuto lo stesso numero di fotogrammi. I 60 FPS medi e il 99% di occupazione media restano obiettivi aperti.

| Fase, ms per frame | Vega 64 | RTX 2080 Ti |
| --- | ---: | ---: |
| Unione degli intervalli GPU calibrati dei comandi | 20,18 | 14,38 |
| Intervallo prima del commit successivo | 0,08 | 0,66 |
| Dal commit alla notifica di invio, nella parte tra due comandi | 0,76 | 0,87 |
| Dopo la notifica, fino al comando successivo | 2,32 | 2,72 |

Gli intervalli tra comandi possono includere le copie e la codifica PyroWave. La sola codifica misurata con timestamp Vulkan costa in media 0,79 ms sulla Vega e 0,88 ms sulla RTX. La notifica riguarda l'ultimo segmento e può arrivare quando il comando è già iniziato. I tempi CPU si sovrappongono a questi valori.

Tra i secondi 45 e 55, la RTX scende a 41,6 FPS e la Vega a 34,7. Sulla RTX la registrazione dei comandi richiede 14,42 ms per fotogramma. Le chiamate di creazione negli heap totalizzano 13,30 ms per fotogramma sui thread del gioco. Di questi, 11,05 precedono la lettura della richiesta e 9,26 coincidono con la registrazione dei comandi. L'anticipo sperimentale dell'invio sulla RTX dà 53,66 FPS contro 53,68. Il risultato non giustifica attivarlo per impostazione predefinita.

Una prova diagnostica separata con `--surfaces` ha contato le barriere su quattro blocchi da dieci secondi interamente compresi nel benchmark e senza dettagli scartati. Sulla Vega sono 485 per fotogramma, di cui 50 per le copie e 152 per il calcolo, su 1.774 fotogrammi. Sulla RTX sono 359, di cui 51 per le copie e 159 per il calcolo, su 2.245 fotogrammi. Queste medie riguardano il campione indicato.

Con 7.056 disegni sintetici e offset variabile, il prelievo dei vertici nello shader ha aumentato il tempo GPU da 0,499 a 0,991 ms sulla Vega e da 0,178 a 0,286 ms sulla RTX. Rimane opzionale. Su entrambe le schede il confronto di 71 casi con Metal Apple ha rilevato la stessa differenza di arrotondamento in un formato normalizzato con entrambe le modalità.

### Ricezione separata

Ripetizione del benchmark completo con la stessa configurazione e lettura delle richieste su un thread dedicato. Una prova per scheda. Entrambe hanno completato la verifica FIFO con zero errori del renderer e zero pacchetti ripetuti. Le due serie di misure non stabiliscono un aumento degli FPS dovuto alla separazione.

| Scheda | FPS medi | GPU media | Fotogrammi | p95 | p99 | Intervallo massimo fra pacchetti |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Radeon RX Vega 64 | 43,15 | 95,70% | 2.775 | 35,73 ms | 41,66 ms | 95,38 ms |
| GeForce RTX 2080 Ti | 53,43 | 87,06% | 3.454 | 28,30 ms | 40,68 ms | 453,47 ms |

Tra i secondi 45 e 55 il tempo di attesa prima che il renderer legga una richiesta di allocazione negli heap scende da 11,05 a 4,01 ms per fotogramma sulla RTX. La coda aggiunge 8,34 ms di attesa. Il tempo dei chiamanti sale da 13,30 a 14,68 ms. Sulla Vega l'attesa prima della lettura scende da 5,91 a 1,74 ms, la coda aggiunge 4,56 ms e il totale passa da 7,87 a 8,40 ms. Sono somme di durate sui thread del gioco. Le differenze di carico e le pause occasionali influiscono sul confronto.

Il gruppo di comandi con almeno 64 dispatch ricorre circa una volta per fotogramma e comprende in media circa 123 dispatch e 20 disegni. Sulla RTX occupa 5,13 dei 14,40 ms GPU misurati per fotogramma e sulla Vega 6,81 dei 20,13 ms. I gruppi senza disegni né dispatch occupano complessivamente 0,65 ms sulla RTX e 0,82 ms sulla Vega. Possono contenere copie, cancellazioni e sincronizzazioni necessarie. I tempi dei gruppi misti includono le eventuali attese interne. Da questi dati non si può dedurre quale quota sia eliminabile.

### Tempi interni agli invii con almeno 64 dispatch

Il [profilo interno](../Tests/NativeLab/ANALISI_OFFLINE.md) usa i command buffer originali. Nel test sintetico `bytes` ciascuna scheda ha completato 80 invii, con 4.096 disegni e 300 dispatch dipendenti per invio. Tutti i controlli dei pixel e dei risultati numerici sono passati. Il renderer ha raccolto dieci campioni per scheda, ciascuno con 23 intervalli. La copia finale viene misurata alla chiusura naturale del comando.

Nel benchmark completo, con le stesse impostazioni, `--submit-clock` e `--inplace`, il renderer ha campionato un invio idoneo ogni otto. Tutti i 762 campioni sono completi. Nessun errore del renderer e nessuna richiesta scartata dall'analizzatore. I tempi nella tabella sono medie per **invio campionato**, in millisecondi.

| Intervallo GPU | RTX 2080 Ti | Vega 64 |
| --- | ---: | ---: |
| Calcolo, compresi i gruppi da 16 dispatch | 2,497 | 3,249 |
| Disegno | 1,560 | 2,167 |
| Intervalli misti o accorpati | 0,854 | 0,932 |
| Attraversamento di un segmento | 0,265 | 0,473 |
| Tempo esterno ai marcatori interni | 0,010 | 0,012 |
| **Intero invio** | **5,186** | **6,834** |

Il calcolo rappresenta il 48,2% del tempo sulla RTX e il 47,5% sulla Vega. I soli gruppi da 16 dispatch occupano in media rispettivamente 1,38 e 1,97 ms per invio. Gli intervalli misti comprendono altri 29–30 dispatch per invio insieme ad altre operazioni. Nella finestra fra i secondi 45 e 55 il calcolo sale a 2,58 e 3,31 ms e il disegno a 1,78 e 2,42 ms.

| Controllo della misura | RTX 2080 Ti | Vega 64 |
| --- | ---: | ---: |
| Invii campionati / altri idonei | 417 / 2.918 | 345 / 2.414 |
| Durata mediana campionati / altri, ms | 5,132 / 5,113 | 6,463 / 6,450 |
| Barriere nei tratti di calcolo per invio | 60,04 | 58,39 |
| Differenza mediana fra intervallo attorno alla barriera e controllo, µs | 0,032 | 1,185 |
| p95 della stessa differenza, µs | 1,088 | 1,185 |

La sonda osserva una barriera del calcolo dopo una scrittura e un intervallo di controllo adiacente sullo stesso flusso. Il dispatch che dipende dalla scrittura può attendere anche **dopo** il secondo timestamp. La differenza fra gli intervalli non quantifica tutta la sincronizzazione. Moltiplicarla per il numero di barriere o sottrarla al calcolo darebbe una stima ingannevole del costo degli shader. Anche le durate campionate e quelle degli altri invii dipendono dal carico di ciascun gruppo.

In queste due esecuzioni diagnostiche la RTX ha registrato 51,26 FPS medi e l'84,92% di occupazione, con tre intervalli di ricezione superiori a 100 ms e un massimo di 446,80 ms. La Vega ha registrato 42,91 FPS e il 93,22%, con un massimo di 93,43 ms. Sulla RTX il gioco ha contato 3.334 fotogrammi e il Mac ne ha ricevuti 3.333 nella finestra di misura. L'ultimo è arrivato 6,63 ms dopo il limite. Sull'intera sessione gli identificativi ricevuti e presentati sono consecutivi. Sulla Vega il gioco e il Mac hanno contato 2.757 fotogrammi nella finestra. Gli obiettivi di 60 FPS e 99% medio restano aperti.

### Costo degli accessi e delle sincronizzazioni

Per isolare il costo delle letture dal Mac, il laboratorio ha ripetuto il benchmark con la build precedente alle ottimizzazioni dei descrittori e delle copie terminali. Ha alternato l'accesso diretto ai buffer Shared e la copia in VRAM dei buffer idonei, tramite `READY_NATIVE_TWIN=0` e `READY_NATIVE_TWIN=1`. Le altre impostazioni e le sonde sono rimaste uguali. Il tempo dei comandi GPU è la somma delle durate calibrate nella scena, divisa per i fotogrammi ricevuti. La variazione comprende anche la manutenzione delle copie locali.

| Scheda | Lettura diretta, ms GPU | Con copia, ms GPU | Differenza | FPS diretti | FPS con copia |
| --- | ---: | ---: | ---: | ---: | ---: |
| Vega 64 | 24,439 | 20,210 | 4,230 ms | 38,12 | 42,91 |
| RTX 2080 Ti | 18,681 | 14,363 | 4,318 ms | 47,96 | 51,26 |

Gli invii di solo disegno spiegano circa 2,45 ms della differenza sulla Vega e 2,44 ms sulla RTX. La Vega ha raggiunto il 99,22% di occupazione con letture dirette, producendo meno fotogrammi. Il tempo GPU può comprendere un'attesa di memoria. Le letture fisiche sul collegamento e gli stalli interni dei singoli shader non sono separabili con i soli timestamp dei comandi.

Il [test controllato del laboratorio](../Tests/NativeLab/README.md) varia indipendentemente la memoria di input e il numero di barriere esplicite. Ogni comando esegue 96 dispatch, 6 MiB di letture logiche dipendenti e 192 KiB di scritture in buffer di uscita distinti. I dati seguenti riguardano il caso da 32 MiB senza copie automatiche, con 16 ripetizioni dopo il riscaldamento. La prova in modalità `--inplace` ha contato 95 barriere di calcolo per comando nel caso con sincronizzazione esplicita e zero nell'altro.

| Tempo GPU mediano per comando | Vega 64 | RTX 2080 Ti |
| --- | ---: | ---: |
| Memoria privata, senza barriere aggiunte | 0,345 ms | 0,385 ms |
| Memoria privata, 95 barriere aggiunte | 1,778 ms | 1,455 ms |
| Memoria condivisa diretta, senza barriere aggiunte | 45,754 ms | 50,629 ms |
| Memoria condivisa diretta, 95 barriere aggiunte | 51,821 ms | 50,961 ms |

La mediana delle differenze appaiate per le 95 barriere è di 1,433 ms sulla Vega e 1,071 ms sulla RTX con memoria privata. Con memoria condivisa diretta le stesse differenze sono 6,069 e 0,370 ms. Il costo dipende quindi anche dalle letture. Sommare una tariffa fissa per barriera al tempo del gioco conterebbe due volte alcune attese. Con la copia locale abilitata, la mediana delle letture condivise senza barriere aggiunte scende a 0,347 ms sulla Vega e 0,373 ms sulla RTX. È un carico sintetico di accessi indiretti, molto più sensibile alla latenza rispetto a molti passaggi del gioco.

### Riuso dei descrittori e barriera finale

La prova `--reuse` alterna due gruppi di buffer per 512 dispatch dipendenti. Su entrambe le schede, in 44 invii compreso il riscaldamento, le scritture dei gruppi di descrittori sono scese da 22.528 a 88. La chiusura del segmento ha assorbito 133 barriere su 177 barriere di copia, compresi i comandi di preparazione e verifica. Con `--separate-blit-end` il conteggio è tornato a 177 e le scritture sono rimaste 88. I controlli dei risultati e delle aree di guardia sono passati in tutte le iterazioni.

Su 40 invii misurati il tempo mediano di registrazione del renderer è sceso da 0,136 a 0,110 ms sulla Vega e da 0,222 a 0,211 ms sulla RTX. Il tempo GPU mediano è passato da 1,556 a 1,550 ms sulla Vega e da 0,985 a 1,046 ms sulla RTX. Sulla RTX la variante con barriera separata ha misurato 0,985 ms. Il minor lavoro sul processore non garantisce un guadagno GPU per questo carico.

Con entrambe le ottimizzazioni e le copie locali attive, il benchmark completo ha dato i risultati seguenti. La diagnostica ha contato solo gli intervalli completi della scena. I totali non comprendono le frazioni ai due estremi.

| Scheda | FPS medi | GPU media | ms GPU per fotogramma | Secondi coperti dai contatori | Barriere finali evitate | Riusi del gruppo precedente |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Vega 64 | 42,36 | 92,73% | 19,963 | 63,44 | 8.402 | 0 |
| RTX 2080 Ti | 52,92 | 85,52% | 14,408 | 63,99 | 10.517 | 7.290 |

Il renderer non ha segnalato errori. La Vega ha avuto quattro intervalli di ricezione oltre 100 ms e la RTX due. Rispetto alla prova precedente con copia locale, la variazione della media è di −0,55 FPS sulla Vega e +1,66 FPS sulla RTX. Un solo confronto per scheda, con pause di durata variabile e contatori aggiuntivi, non dimostra che la differenza di FPS sia causata dalle modifiche. Sulla Vega il test sintetico riusa il gruppo precedente, mentre la scena reale cambia almeno un elemento delle associazioni candidate.

### Riuso dei singoli descrittori

Una successiva modifica per il percorso con descriptor buffer conserva due rappresentazioni per posizione anche quando il gruppo intero cambia. Con una posizione costante su tre, la prova privata da 32 MiB ha evitato 4.275 codifiche su 12.960 su ciascuna scheda, forzando questo percorso anche sulla RTX. I tempi GPU mediani sono rimasti intorno a 0,35 ms sulla Vega e 0,38 ms sulla RTX. Il tempo CPU mediano di registrazione è salito da 29,67 a 30,46 µs sulla Vega e da 36,25 a 40,17 µs sulla RTX. Si osservano meno chiamate al driver senza un guadagno di tempo dimostrato. La selezione automatica della RTX continua a usare i descriptor set tradizionali. Nel benchmark con la sonda delle attese, la Vega ha evitato 23.066 codifiche su 618.016 posizioni, il 3,73%, in 63,36 s di intervalli completi.

### Quando la grafica aspetta la RAM del Mac

Prove separate con `--transfer-clock`, `--inplace`, `--submit-clock` e `READY_NATIVE_TWIN=1`, sulla stessa scena a 1080p. Su entrambe le schede il runtime ha selezionato la coda di copia separata. Il trasferimento può avanzare mentre la GPU esegue lavoro precedente. Il semaforo timeline impedisce alla coda principale di superare il punto di attesa finché il lotto non è completo. La maschera `ALL_COMMANDS` copre anche il lavoro successivo che non utilizza direttamente i byte copiati. La CPU invia il lavoro senza attendere la conclusione della copia.

| Misura sulla scena completa | RTX 2080 Ti | Vega 64 |
| --- | ---: | ---: |
| Durata analizzata | 68,25 s | 64,43 s |
| Fotogrammi ricevuti nella finestra | 3.011 | 2.639 |
| Copie anticipate, MB decimali per fotogramma | 8,083 | 8,111 |
| Intervalli di memoria copiati per fotogramma | 178,82 | 192,40 |
| Lotti anticipati registrati | 24.723 | 13.432 |
| Lotti per fotogramma | 8,21 | 5,09 |
| Ancora in corso al controllo sulla CPU | 24.589 (99,46%) | 12.522 (93,23%) |
| Aggiornamenti ordinati sulla coda grafica per fotogramma | 1,50 | 1,62 |
| Volume di questi aggiornamenti per fotogramma | 0,257 MB | 0,228 MB |
| Pacchetto PyroWave per fotogramma | 1,040 MB | 1,039 MB |

Conteggi logici del renderer. Gli aggiornamenti sulla coda grafica raggruppano più intervalli. Restano ordinati quando un lavoro precedente può scrivere il buffer sorgente, quando la nuova allocazione può essere ancora in uso o quando una copia anticipata scavalcherebbe un aggiornamento già accodato. Il loro conteggio non è il numero di blocchi della GPU. Anche l'accesso diretto dello shader alla RAM può attendere i dati senza passare per un semaforo.

| Sonda sulla coda grafica | RTX 2080 Ti | Vega 64 |
| --- | ---: | ---: |
| Coppie valide | 773 | 419 |
| Mediana attorno all'attesa | 6,144 µs | 5,037 µs |
| Mediana del controllo | 0,000 µs | 5,037 µs |
| Mediana delle differenze appaiate | 5,632 µs | 0,000 µs |
| p95 delle differenze | 1.062,528 µs | 0,296 µs |
| Massimo delle differenze | 3.039,392 µs | 77,630 µs |
| Differenze oltre 100 µs | 59 | 0 |
| Differenze oltre 1 ms | 43 | 0 |

La sonda campiona un lotto ogni 32 sulla coda separata. Conta la differenza tra due intervalli GPU adiacenti, uno con l'attesa originale e uno di controllo. Misura anche gli effetti della pianificazione e delle sonde stesse. Sulla RTX, tutte le 59 differenze oltre 100 µs appartengono ai 198 lotti campionati da almeno 1 MiB. I 43 oltre 1 ms hanno dimensione mediana di 4,295 MiB. Sulla Vega, 197 differenze sono negative. L'attesa mediana è indistinguibile dal controllo. Il risultato non dimostra l'assenza di attese. La sonda non isola il tempo totale di blocco della scheda e non misura la latenza del solo cavo.

Il thread di raccolta aspetta la fence di PyroWave prima di leggere il pacchetto compresso. La sola codifica GPU costa in media 0,884 ms sulla RTX e 0,793 ms sulla Vega. Non sono state osservate richieste esplicite di rilettura di buffer o texture, né svuotamenti sincroni della sessione nella finestra. Questo non esclude accessi diretti alla memoria condivisa. Nella prova RTX il gioco ha contato 3.012 fotogrammi, di cui uno ricevuto 12,20 ms oltre il limite. Gli identificativi dell'intera sessione sono consecutivi su entrambe le schede.

Le esecuzioni con la sonda hanno prodotto 44,13 FPS sulla RTX e 40,97 FPS sulla Vega. La RTX ha avuto 27 intervalli oltre 100 ms, il maggiore di 723,20 ms. La Vega ne ha avuti tre, il maggiore di 105,26 ms. Questi risultati diagnostici non sostituiscono le prove prestazionali. Le attese campionate non bastano a spiegare gli scatti più lunghi.

Una prova distinta con `--pcie` ha registrato sulla RTX 609,65 MiB/s verso la scheda e 139,47 MiB/s verso il Mac, con copertura del 95,23%. Nella stessa finestra Ready ha contato 370,17 MiB/s di copie anticipate e 46,55 MiB/s di pacchetti compressi. Sulla Vega il sensore ha restituito 2,98 e 58,86 MiB/s, contro 328,15 MiB/s di copie anticipate e 42,43 MiB/s di pacchetti. Il [limite del contatore AMD](OPENPCI.md) impedisce di usare il primo valore come volume delle letture dal Mac. I contatori PCIe, i byte logici copiati e la capacità del collegamento Thunderbolt sono misure diverse.

### Traduzione degli shader e codice prodotto dal driver

Per isolare la traduzione ho ricompilato offline 350 pipeline con lo stesso RADV 26.3.1 di Ready, il profilo Vega 10 simulato e i descrittori in buffer. Il confronto usa gli stessi input per ciascuna variante. I gruppi di lavoro compute erano noti. Parte dello stato grafico è ricostruita, inclusi formati dei vertici, blending e profondità. I conteggi sommano una volta ciascuno dei 549 stadi, senza pesare il numero di invocazioni o la durata. Sono esclusi prologhi ed epiloghi separati.

| Stadio | Eseguibili | Istruzioni iniziali | Con letture adiacenti unite | Versione attuale | VMEM iniziali → attuali |
| --- | ---: | ---: | ---: | ---: | ---: |
| Calcolo | 127 | 148.973 | 135.746 | 135.919 | 3.573 → 2.467 |
| Vertici | 223 | 144.524 | 104.523 | 106.080 | 7.402 → 3.292 |
| Frammenti | 199 | 289.502 | 271.564 | 289.777 | 5.448 → 4.756 |

Dopo l'unione delle letture ho isolato le due parti di `shader.patch`. Per i frammenti, la sola verifica dell'indirizzo con operazioni a 32 bit aggiunge 11 salti e 783 istruzioni. La sola gestione condizionale delle dimensioni delle texture aggiunge 3.067 salti e 17.168 istruzioni. Insieme aggiungono 3.068 salti e 18.213 istruzioni. Gli effetti interagiscono durante la compilazione. Il ramo permette di evitare la richiesta delle dimensioni quando le coordinate sono già normalizzate.

Rispetto alla configurazione iniziale, nei frammenti le istruzioni scalari salgono da 93.556 a 109.946 e quelle vettoriali scendono da 162.881 a 142.658. La somma degli spill di registri scalari sale da 262 a 365, concentrati in 14 stadi anziché 18. Nessuno spill di registri vettoriali o uso di memoria scratch nel campione. Questi dati non quantificano il traffico verso la RAM del Mac. La capacità teorica di ospitare gruppi di thread concorrenti migliora in 42 frammenti e peggiora in uno. Restano da misurare la frequenza dei rami e i tempi GPU delle varianti.

#### Confronto esplorativo con vkd3d-proton

Il percorso Windows parte da DXIL. Quello macOS parte da AIR. Per confrontare il codice generato ho compilato entrambi i gruppi di SPIR-V con lo stesso RADV offline. Il gruppo Windows proviene da una cache NVIDIA. La presenza dei riferimenti alle pipeline anche nell'archivio AMD è un filtro aggiuntivo. L'abbinamento per stadio, dimensioni del gruppo, costanti, operazioni sulle immagini e funzioni intrinseche è euristico. Non stabilisce identità degli shader né equivalenza del lavoro.

| Criterio cumulativo per il calcolo | Coppie candidate | Mediana dei rapporti tra istruzioni Ready e riferimento |
| --- | ---: | ---: |
| Punteggio almeno 0,90 | 17 | 1,64× |
| Margine di almeno 0,10 sul secondo candidato | 6 | 2,03× |
| Riferimento presente anche nell'archivio AMD | 3 | 2,61× |

Nelle sei coppie con margine sufficiente compaiono 342 addizioni scalari contro 22, 140 caricamenti scalari contro 49 e 76 istruzioni immagine per parte. Sono somme statiche. Il risultato dipende dalla selezione e non stima un rapporto tra tempi GPU. Il [percorso buffer di dxil-spirv](https://github.com/HansKristian-Work/dxil-spirv/blob/7ce4a2d2aae92fd4a078c10a59178bafa0668af0/opcodes/dxil/dxil_buffer.cpp#L645-L707) suggerisce di verificare quando usare una catena di accesso tipizzata o un offset a 32 bit con riporto. In Metal occorre conservare allineamento e controllo sull'indirizzo effettivo, inclusi gli scostamenti negativi.

#### Verifica con il benchmark su schede esterne

Prove separate con la stessa configurazione 1080p e [statistiche degli eseguibili Vulkan](../Tests/NativeLab/ANALISI_OFFLINE.md#statistiche-degli-eseguibili-vulkan) attive. Il profilo comprende le pipeline create durante tutta la sessione, anche fuori dalla scena cronometrata. Può includere varianti compilate ma mai eseguite. L'opzione modifica l'uso della cache delle pipeline e può incidere sui tempi. Queste prove diagnostiche non sostituiscono le misure di prestazione senza cattura.

Sulla Vega 64 il driver ha restituito 2.493 eseguibili da 1.883 pipeline finali, senza errori di interrogazione. Una volta fissati stadio e dimensione del sottogruppo, ho confrontato 15 statistiche numeriche di ogni eseguibile con il campione offline. I campi coprono istruzioni, dimensione del codice, registri e spill scalari e vettoriali, LDS, scratch, sottogruppi per SIMD, VALU, SALU, VMEM, SMEM, salti e copie.

| Stadio | Eseguibili reali | Corrispondenze con il campione offline | Univoche in entrambi gli insiemi | Istruzioni mediane | VGPR mediani | SALU sul totale istruzioni |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Calcolo | 1.191 | 127 su 127 | 120 | 1.185 | 52 | 25,02% |
| Vertici | 692 | 51 su 223 | 14 | 472 | 64 | 23,23% |
| Frammenti | 610 | 129 su 199 | 55 | 838 | 28 | 40,45% |

Per ogni combinazione di valori ho contato il minimo delle due frequenze. Una corrispondenza numerica non prova l'identità binaria. Nei 55 frammenti con corrispondenza univoca, rispetto alla variante con le sole letture unite, la ricompilazione attuale porta i salti da 337 a 703 e le SALU da 12.580 a 14.833. La somma dei VGPR scende da 1.668 a 1.568 e il conteggio VMEM rimane a 510. Nei 120 stadi di calcolo con corrispondenza univoca i salti passano da 2.884 a 3.421 e i VGPR da 5.312 a 5.140.

Per 623 eseguibili di calcolo su Vega, le righe di istruzioni riconosciute nel disassemblato coincidono in ogni caso con il totale del driver. Delle 998.488 istruzioni, 39.037 rientrano nella classe di sincronizzazione. Queste istruzioni comprendono anche attese interne alla scheda. Non sono un conteggio di trasferimenti Thunderbolt o di cicli persi. Il limite complessivo ha escluso 564 testi e il limite per rappresentazione o una lettura incompleta ne ha esclusi quattro. La grafica collegata da librerie ha fornito solo statistiche numeriche.

Per 198 eseguibili di calcolo il compilatore stima al massimo due gruppi di 64 thread residenti per SIMD. In questo insieme le mediane sono 124 VGPR e 3.254,5 istruzioni. Per i 356 eseguibili con capacità di almeno otto gruppi le mediane sono 24 VGPR e 332,5 istruzioni. Si osservano spill scalari in 42 eseguibili di calcolo e 40 di frammento. Nessun eseguibile riporta spill vettoriali o memoria scratch. La pressione sui registri è un candidato per ulteriori misure. La capacità teorica non misura l'occupazione effettiva.

Sulla RTX 2080 Ti il driver ha restituito 2.588 eseguibili da 1.974 pipeline senza errori di interrogazione. Nei 1.286 eseguibili di calcolo interrogati per il testo non ha offerto una disassemblazione SASS riconoscibile. Per la grafica collegata il profiler non richiede il testo. Il rapporto esclude 2.588 valori di memoria locale sopra il limite di plausibilità. I conteggi per thread NVIDIA e i VGPR AMD hanno significato specifico per l'architettura.

| Stadio RTX | Eseguibili | Byte di codice mediani | Registri per thread mediani | Registri per thread p95 | Eseguibili con almeno 96 registri |
| --- | ---: | ---: | ---: | ---: | ---: |
| Calcolo | 1.286 | 17.280 | 63 | 128 | 124 |
| Vertici | 688 | 9.088 | 78 | 183 | 269 |
| Frammenti | 614 | 12.736 | 56 | 96 | 36 |

| Scena con cattura | FPS medi | Durata | Fotogrammi ricevuti | GPU occupata in media | GPU occupata, mediana | Pause oltre 100 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Vega 64 | 43,04 | 64,39 s | 2.771 | 94,64% | 99% | 3 |
| RTX 2080 Ti | 54,41 | 64,53 s | 3.511 | 89,54% | 90% | 2 |

Nessun errore del renderer. I sensori indicano attività complessiva della GPU e non distinguono lavoro utile, costi di traduzione e attese interne. L'obiettivo di 60 FPS medi e 99% di lavoro utile resta aperto. Per stabilire una priorità fra calcolo degli indirizzi, campionamento e pressione sui registri occorre associare le statistiche ai tempi e alle frequenze dei singoli carichi.

### Ottimizzazioni di indirizzi, campionamento e registri

La versione 2729 del traduttore invalida le precedenti traduzioni in cache. Il confronto usa come riferimento la 2728 del commit `b5b399d`. Le patch si applicano allo stesso sorgente di metal2vulkan su AMD e NVIDIA. Il [calcolo degli offset di dxil-spirv](https://github.com/HansKristian-Work/dxil-spirv/blob/7ce4a2d2aae92fd4a078c10a59178bafa0668af0/opcodes/dxil/dxil_buffer.cpp#L645-L707) e la gestione degli indici di risorsa di vkd3d-proton 3.2 hanno orientato il lavoro. L'implementazione usa le analisi AIR di metal2vulkan.

- `bounded-address.patch` usa uno spostamento in byte a 32 bit con riporto sulla base a 64 bit quando può dimostrare che l'intero spostamento è compreso fra zero e il massimo di un intero senza segno a 32 bit. Verifica costante, prodotti e somma. Conserva il calcolo esteso per indici negativi, intervalli incerti e puntatori di induzione dei cicli. Controlla l'indirizzo finale anche dopo un riporto.
- `sampler-reuse.patch` riusa il test della modalità del campionatore, la dimensione convertita del piano e il reciproco già previsto per le coppie di slot. Per riusare un risultato, la sua definizione deve precedere ogni percorso che raggiunge il nuovo uso. Restano le divisioni originali per coordinate e gradienti, la scelta del centro del texel e la protezione delle interrogazioni condizionali.
- `uniform-indexing.patch` rimuove `NonUniform` per gli indici di campionamento che il traduttore dimostra uniformi nel gruppo di lavoro o sull'intero disegno, se il dispositivo abilita l'indicizzazione dinamica. L'uniformità nel solo quad è insufficiente. La patch avvicina al primo uso anche le letture ordinarie delle costanti push e i calcoli puri che ne dipendono, nei blocchi attraversati una volta da tutti i percorsi.

Nel confronto offline con la stessa libreria RADV e lo stesso profilo Vega 10, i 518 moduli intermedi appaiati per la sola modifica del campionamento passano da 7.344 a 6.425 conversioni da intero senza segno a float. Restano 8.554 divisioni in virgola mobile. La sola analisi di uniformità porta le marcature `NonUniform` da 16.053 a 3.716. In entrambi i confronti isolati i conteggi finali delle istruzioni e dei registri di RADV restano invariati sui 549 stadi. Il solo calcolo degli indirizzi elimina 815 istruzioni statiche, aumenta di 14 la somma degli spill scalari nei frammenti e migliora la capacità teorica di ospitare gruppi concorrenti in otto stadi di vertice.

Con le tre modifiche insieme, compreso lo spostamento delle letture delle costanti push, il totale statico passa da 531.776 a 530.852 istruzioni (−0,17%). Le somme dei registri vettoriali variano di +8 in calcolo, −124 nei vertici e zero nei frammenti. La capacità teorica di ospitare gruppi concorrenti migliora in otto stadi di vertice e peggiora in uno di calcolo. Gli spill scalari dei frammenti aumentano di 14. Nessuna variazione di VMEM o memoria scratch. Non si può dedurre un guadagno sugli FPS dal solo conteggio delle istruzioni.

La verifica usa una ricostruzione dalla revisione fissata, 152 test mirati del traduttore, 133 test del renderer con due esclusi e il laboratorio ricreato dal repository. Le prove fuori schermo `descriptors` e `flow --scenario bytes` sono passate su entrambe le schede. Sulla Vega sono attivi i descriptor buffer, sulla RTX i descriptor set.

Il benchmark completo usa la stessa configurazione 1080p media, il ritorno PyroWave, `READY_NATIVE_TWIN=1`, `--no-detail`, `--local-trace`, `--submit-clock` e `--inplace`. La raccolta `--pipeline-stats` è disattivata per entrambe le versioni. Il primo avvio della nuova versione su ciascuna scheda è escluso dal confronto perché ricrea la cache. Una prova di riferimento RTX ha superato il limite del supervisore durante l'avvio ed è stata ripetuta. Le medie FPS e i percentili dei tempi provengono dal gioco. Le pause si riferiscono agli intervalli tra fotogrammi ricevuti da Ready.

| Scheda e configurazione | FPS medi | Frame time mediano | p95 | GPU occupata in media | Pause oltre 100 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Vega 64, 1080p Medio di riferimento, 2728 | 43,49 | 22,03 ms | 35,51 ms | 97,83% | 0 |
| Vega 64, 1080p Medio di riferimento, 2729 | 43,01 | 22,06 ms | 35,28 ms | 96,65% | 2 |
| RTX 2080 Ti, 1080p Medio di riferimento, 2728 | 53,12 | 17,65 ms | 29,00 ms | 86,75% | 3 |

Le due esecuzioni sulla Vega non mostrano un miglioramento prestazionale. La differenza è di −0,48 FPS con una sola prova valida per versione. Sulla RTX la nuova prova a Medio ha coinciso con una compilazione esterna durante il riscaldamento. Il successivo cambio di preset impedisce di attribuire la differenza tra Medio e Ultra alle patch.

#### Profili acquisiti dal menu di Cyberpunk 2077 per macOS 2.51

Le impostazioni del laboratorio provengono dal menu del gioco. Dopo la selezione di Bassa e Ultra ho disattivato il ridimensionamento MetalFX. Il gioco indica Personalizzata. I controlli comprendono la qualità delle texture, la densità della folla, le impostazioni grafiche di base e avanzate, la risoluzione e la disattivazione di upscaling, risoluzione dinamica, generazione dei fotogrammi e ray tracing. VSync e limite FPS sono disattivati. Le [configurazioni per scheda](../Tests/NativeLab/README.md#profili-del-benchmark-acquisiti-dal-menu) restano nel laboratorio privato.

| Scheda e profilo effettivo | FPS medi | Frame time mediano | p95 | GPU occupata in media | Fotogrammi |
| --- | ---: | ---: | ---: | ---: | ---: |
| Vega 64, 1920×1080 Low | 46,81 | 20,61 ms | 32,38 ms | 96,64% | 3.009 |
| RTX 2080 Ti, 1920×1080 Ultra | 44,60 | 21,95 ms | 32,77 ms | 91,02% | 2.885 |

Sulla Vega 64 a 1920×1080 Low, il riferimento comunicato per il PC Windows è di 68 FPS medi. Ready su macOS registra 21,19 FPS in meno (−31,2%). Il tempo medio per fotogramma, calcolato prima degli arrotondamenti, è di 21,36 ms su Ready e 14,71 ms sul PC Windows. Per raggiungere 60 FPS occorre ridurlo di 4,69 ms, per raggiungere 68 FPS di 6,66 ms. Il confronto riguarda i due sistemi completi e non isola il costo del traduttore.

Il riferimento per la Vega è ora 1920×1080 Low. La prova aveva richiesto 2560×1440, ma il gioco e PyroWave hanno entrambi riportato 1920×1080. Il laboratorio l'ha quindi esclusa dal confronto a 1440p. La verifica successiva con il profilo Full HD ha confermato tutti i 65 valori di grafica, video e densità della folla presenti nella configurazione del menu. Il gioco ha registrato 3.009 fotogrammi in 64,28 secondi, senza errori del renderer o intervalli di ricezione superiori a 100 ms. La finestra del gioco è correlata alle presentazioni con coefficiente 0,999.

Rispetto alla configurazione Media a 1080p con la stessa versione, gli intervalli GPU misurati per fotogramma passano da 20,34 a 18,70 ms. I gruppi con solo disegno scendono da 6,85 a 6,53 ms, quelli con solo calcolo da 1,14 a 0,96 ms e quelli misti da 11,52 a 10,61 ms. Il resto comprende passaggi senza disegni e altri invii. La copertura degli intervalli GPU calibrati è 87,52%. I 2,67 ms per fotogramma scoperti non sono automaticamente attese della CPU o del collegamento.

Sulla RTX la finestra di 64,68 secondi è stata correlata con coefficiente 0,998, senza errori del renderer. I gruppi con solo disegno coprono 4,25 ms per fotogramma, quelli con solo calcolo 0,99 ms e quelli misti 13,39 ms. La somma GPU è 19,47 ms per fotogramma, la copertura calibrata è 86,82%. I 71 FPS di riferimento comunicati per Wine ARM con vkd3d corrispondono a 14,08 ms per fotogramma. Il percorso macOS richiede 22,42 ms in media. La differenza di 8,34 ms riguarda l'intero percorso, incluse le differenze fra le due versioni del gioco.

### Disegni, indirizzi, descrittori e layout con il traduttore 2730

La versione 2730 introduce cinque interventi generali per le GPU esterne. I riferimenti per il confronto restano 1920×1080 Low sulla Vega 64 e 1920×1080 Ultra sulla RTX 2080 Ti, con i valori acquisiti dal menu. Entrambe le prove usano PyroWave, VSync e limite FPS disattivati, nessun upscaling, nessuna generazione dei fotogrammi, nessuna risoluzione dinamica e nessun ray tracing.

- Per i disegni diretti indicizzati il renderer riusa un binding precedente soltanto se `firstIndex` raggiunge gli stessi byte nel buffer logico corrente, senza conversioni inesatte o overflow. I comandi indiretti, gli indici di riavvio e i percorsi che possono trasformare il comando in indiretto mantengono il proprio binding. Le posizioni ordinarie dei buffer di vertici hanno un indice diretto e fino a otto binding contigui possono essere aggiornati insieme.
- Per gli accessi a indirizzi a 64 bit il traduttore riusa l'allineamento, la posizione del byte e il controllo dell'indirizzo finale dove la definizione domina il nuovo uso. Non riusa dati letti dalla memoria. Le letture con estensione dimostrata entro i 64 byte della regione di zeri possono selezionare la base una sola volta. Il limite di 64 byte include l'allineamento. La scelta tra operazioni a parole e a 64 bit dipende dal riuso previsto.
- La cache del gruppo di descrittori 0 conserva fino a otto versioni immutabili per registrazione. Il confronto verifica i descrittori oltre alla chiave di ricerca. Le risorse restano valide fino al completamento. Il percorso predefinito conserva la distinzione tra offset di storage buffer e intervalli dei buffer uniformi.
- Una cancellazione identica può continuare il rendering esistente per un singolo attachment RGBA8 diretto, privato e indipendente, con contenuto ancora intatto e senza disegni intervenuti. Il renderer evita così due transizioni. Quando i vincoli di ordine e visibilità lo permettono, la barriera di rientro di fine passaggio confluisce in quella di fine segmento, conservando la transizione necessaria.
- La [misurazione per pipeline](../Tests/NativeLab/ANALISI_OFFLINE.md#tempi-gpu-per-pipeline) usa coppie di timestamp nel command buffer originale e identificativi anonimi validi solo nella sessione.

Sul campione offline a parità di RADV e di profilo Vega 10, i 549 stadi passano da 530.852 a 523.696 istruzioni statiche (−1,35%). Gli spill scalari dei frammenti scendono da 379 a 207. Il numero massimo teorico di gruppi residenti migliora in due stadi di calcolo e nove di frammento, peggiora in dieci di vertice. I conteggi VMEM e SMEM restano invariati. Il replay non pesa i singoli stadi in base alla frequenza di esecuzione.

#### Benchmark completo

Dopo la ricompilazione, la prima esecuzione per scheda usa `--pipeline-times` per la diagnostica e il riscaldamento. La seconda usa `--inplace` come il riferimento, con `--local-trace`, `--submit-clock`, `--no-detail` e `READY_NATIVE_TWIN=1`. I tempi mediani e p95 provengono dal gioco. La percentuale di attività proviene dai sensori e include anche lavoro ausiliario e attese interne. I risultati sono singole esecuzioni.

| Scheda | FPS 2729 | FPS 2730 | Mediana | p95 | GPU media | Fotogrammi |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Vega 64 Low | 46,81 | 46,95 | 20,41 ms | 32,42 ms | 94,96% | 3.023 |
| RTX 2080 Ti Ultra | 44,60 | 43,94 | 22,06 ms | 33,54 ms | 90,95% | 2.844 |

In entrambe le sessioni il renderer ha ricevuto e codificato tutti i fotogrammi della finestra, con zero errori e due intervalli di ricezione oltre 100 ms. La somma dei tempi GPU dei gruppi per fotogramma passa da 18,70 a 18,29 ms sulla Vega e da 19,47 a 19,45 ms sulla RTX. La variazione degli FPS non dimostra un'accelerazione ripetibile. Rispetto ai riferimenti comunicati di 68 FPS su PC Windows e 71 FPS su Wine ARM con vkd3d restano rispettivamente 21,05 e 27,06 FPS da recuperare. Il confronto tra piattaforme non isola il costo di traduzione.

| Contatori negli intervalli completi | Vega 64 Low | RTX 2080 Ti Ultra |
| --- | ---: | ---: |
| Copertura temporale | 99,48% | 98,97% |
| Binding degli indici evitati | 541.064 | 685.606 |
| Barriere finali accorpate | 23.401 | 0 |
| Cancellazioni identiche evitate | 0 | 0 |
| Gruppi di descrittori riscritti | 604.458 su 619.498 | 90.369 su 599.977 |
| Riscritture per offset o intervallo uniforme | 490.117 | 35 |
| Riusi oltre le due versioni precedentemente disponibili | 0 | 17.212 |

Sulla RTX la quota di riscritture scende dal 17,92% al 15,06%. Sulla Vega rimane al 97,57%. Le differenze di offset o intervallo uniforme costituiscono l'81,08% delle scritture Vega. La prova sintetica `descriptors` ha controllato i pixel dopo cancellazioni uguali e diverse e disegni indicizzati con offset crescenti e ritorno al primo. Nella scena cronometrata non è stata osservata alcuna cancellazione ripetuta idonea.

La prova diagnostica sulla Vega ha selezionato 3.414 invii. Ha ottenuto 2.548 coppie valide, 817 invii senza candidati diretti e 49 esclusioni senza un singolo lancio attribuibile. Sulla RTX i corrispondenti valori sono 3.562, 2.683, 845 e 34. Alcuni dei primi posti in classifica dipendono da una o due osservazioni. I campioni non costituiscono tempi esclusivi per shader.

La variante opzionale `--storage-constant-views`, compilata dopo queste misure, resta disattivata per impostazione predefinita. Il suo effetto su prestazioni e correttezza sulle due schede resta da verificare.

### Renderer nel processo del gioco

Misure del 31 dicembre 2026. Cyberpunk 2077 per macOS, originale e senza modifiche, disegna con il renderer Rust e con il driver Vulkan di Linux tradotto nel proprio processo. Il proprietario della scheda resta un processo separato. Il [percorso](NATIVE_GAMES.md#renderer-nel-processo-del-gioco) è stato chiesto con `READY_NATIVE_IN_PROCESS=1`, prima che diventasse quello ordinario. Impostazioni, traduttore 2730, `READY_NATIVE_TWIN=1`, `--no-detail` e `--local-trace` sono quelli delle prove precedenti. Il percorso separato aveva attivi anche `--inplace` e `--submit-clock`.

| Scheda, 1920×1080 | Percorso | FPS medi | Mediana | p95 | p99 | Intervallo massimo | GPU media | Fotogrammi |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Vega 64 Low | separato | 46,95 | 20,41 ms | 32,42 ms | non riportato | 123,45 ms | 94,96% | 3.023 |
| Vega 64 Low | nel gioco | 47,23 | 19,91 ms | 32,03 ms | 37,52 ms | 70,28 ms | 96,53% | 3.034 |
| RTX 2080 Ti Ultra | separato | 43,94 | 22,06 ms | 33,54 ms | non riportato | 402,01 ms | 90,95% | 2.844 |
| RTX 2080 Ti Ultra | nel gioco | 45,04 | 21,60 ms | 34,84 ms | 40,10 ms | 70,91 ms | 93,25% | 2.893 |

Una prova valida per scheda. I percentili dei tempi provengono dal gioco, l'intervallo massimo dalle immagini ricevute sul Mac. Nessun errore del renderer e nessun intervallo oltre 100 ms. In entrambe le prove PID del gioco, sessione di Ready, ammissione del servizio, renderer, tracce ed elenco dei processi del kernel coincidono. `ReadyNativeGPU` non è mai comparso. Il gioco termina con lo stato 134 dopo il benchmark, come sul percorso Apple.

La media cambia poco perché la scheda è già il limite. L'obiettivo di 60 FPS non è raggiunto. Restano i riferimenti di 68 FPS per la Vega su PC Windows e di 71 FPS per la RTX con Wine ARM e vkd3d.

La prima esecuzione sulla RTX, a cache fredda, ha dato 25,61 FPS con 14 intervalli oltre 100 ms, il maggiore di 16,58 secondi. Il driver NVIDIA conserva gli shader compilati separatamente per ogni programma e quindi li ricompila quando il renderer passa nel gioco. Questa prova è esclusa dal confronto.

| Costo per fotogramma | Vega 64 | RTX 2080 Ti |
| --- | ---: | ---: |
| CPU del processo del gioco, tutti i thread | 48,10 ms | 68,04 ms |
| di cui thread di rendering di Ready | 4,37 ms | 4,85 ms |
| di cui altri thread del renderer | 3,76 ms | 6,74 ms |
| CPU del proprietario della scheda | 6,22 ms | 2,38 ms |
| Commit nel frontend, CPU | 0,30 ms | 0,34 ms |
| Comandi e dati consegnati senza copia | 2.567 KiB | 3.283 KiB |
| Comandi e dati copiati | 6,7 KiB | 8,3 KiB |

I tempi CPU provengono dai conti del kernel e si sommano fra thread paralleli.

#### Percorso ordinario e copie in VRAM

Dal 31 dicembre 2026 il renderer nel gioco è il percorso ordinario. Queste prove non chiedono alcun percorso: lo sceglie Ready. Stesse impostazioni, traduttore 2730, coda delle copie della Vega attiva. Un giro per caso, senza intervalli oltre 100 ms salvo uno di 280 ms sulla RTX con le copie. Nessun errore del renderer.

| 1920×1080 | Senza copie in VRAM, come in Ready | Con `READY_NATIVE_TWIN=1`, come nel laboratorio |
| --- | ---: | ---: |
| Vega 64 Low | 42,51 FPS | 53,68 FPS |
| RTX 2080 Ti Ultra | 39,52 FPS | 46,13 FPS |

Le altre misure di questa pagina con `READY_NATIVE_TWIN=1` non descrivono quindi ciò che vede chi avvia il gioco da Ready. [Il motivo per cui le copie restano su richiesta](NATIVE_GAMES.md#riuso-delle-associazioni-dei-buffer) riguarda la correttezza e non le prestazioni.

#### Copie con il motore dedicato della Vega

Misure del 31 dicembre 2026, Vega 64, 1920×1080 Low, renderer nel gioco. RADV esegue le copie anticipate con gli shader su una coda di calcolo, e ogni barriera fra due copie svuota la cache L2 usata dal disegno. Con la coda di trasferimento del driver le esegue il motore di copia della scheda. Le prove usano un traduttore sperimentale con shader più brevi, che non fa parte di questa versione. Contano quindi le differenze fra le due colonne, non i valori assoluti.

| | Coda di calcolo | Motore di copia |
| --- | ---: | ---: |
| FPS medi, giri senza immagini salvate | 53,07 · 52,74 · 51,60 | 62,58 · 61,44 · 60,69 |
| FPS medi con immagini salvate | 52,24 | 58,55 |
| Lavoro della GPU per fotogramma | 16,4 ms | 13,9 ms nel primo giro |

Nel primo giro con il motore di copia una scena aveva circa il 15% di disegni in meno. Nei secondi con gli stessi disegni il lavoro della scheda cala fra il 13 e il 15%. Le immagini campionate sono corrette e il renderer non ha riportato errori. Il motore di copia scrive nella VRAM senza passare dalla L2. La lettura del codice di RADV indica che nessuno shader può trovarvi dati superati: il primo invio che usa una copia porta sempre l'attesa del suo semaforo, e un invio con un'attesa comincia svuotando L2, L1 e cache delle istruzioni. Manca una prova dedicata sulla scheda.

#### Traduzione dei driver

| Driver | Librerie | Istruzioni sostituite | Codice aggiunto | Prima traduzione |
| --- | ---: | ---: | ---: | ---: |
| AMD RADV | 1 | 8.965 | 56,1 KiB | 0,38 s |
| NVIDIA 620.85.02 | 8 | 17.396 | 94,7 KiB | 2,28 s |

Le letture di `TPIDR_EL0` sono contate a parte: 9 per RADV e 11.649 per NVIDIA. Il codice aggiunto è quello della versione 102 del traduttore. Con le librerie già in cache la preparazione richiede circa 2 ms. Nelle prove senza scheda, la compilazione delle pipeline con un solo thread richiede il 95,5% del tempo del caricatore ordinario su RADV e il 96% su NVIDIA. La registrazione di un disegno costa fra il 96% e il 98% su RADV e circa il 90% su NVIDIA. RADV tradotto e originale hanno prodotto gli stessi 1.699 risultati sotto interruzioni continue. Il driver NVIDIA contiene un piccolo compilatore a tempo di esecuzione, che in questo processo non ottiene memoria eseguibile. In quel caso usa il proprio percorso alternativo.

#### Prove sintetiche nel processo

I titoli di prova `window`, `flow`, `descriptors` e `heap` sono passati su entrambe le schede. `window` ha consegnato 352 immagini corrette su 352 sulla Vega e 319 su 319 sulla RTX. `flow` ha completato 73.362 invii sulla Vega e 110.499 sulla RTX, senza errori. Dopo ogni prova la scheda risultava libera e senza quarantena. Le quattro prove sono state ripetute con lo stesso esito dopo la revisione del traduttore dei driver, che ha portato la cache alla versione 102. I benchmark precedono quella revisione. Le istruzioni sostituite sono le stesse.

## NVIDIA e limiti di validazione

La [simulazione NVIDIA](../Tests/NativeNVIDIA/README.md) esercita i componenti Ready con un endpoint sintetico 10de:1e07. Ha verificato quattro serie da 42 fotogrammi (framebuffer, PyroWave 4:2:0 e 4:4:4, schermo simulato) e quattro rifiuti. La parte monitor è stata verificata anche su un pannello software SwiftShader con 24 flip, tre sequenze di ridimensionamento e il ritorno alla libreria.

La convalida SPIR-V usa i [profili pubblici di metal2vulkan](https://github.com/steelbrain/metal2vulkan/tree/b708b83fd279bdd1074c0431905e0cb5a9361824/crates/metal2vulkan-validation/profiles). Dodici moduli per profilo hanno superato la convalida per RTX 5080, RTX 5080 Laptop, GTX 1060 e Radeon 780M. Questi profili descrivono le capacità dei dispositivi. Le misure di prestazione NVIDIA riportate sopra provengono dalla RTX 2080 Ti fisica.

I risultati valgono per i carichi descritti. Non è stato misurato un punteggio ufficiale di 3DMark su questo percorso. La configurazione è [sperimentale](NATIVE_GAMES.md).
