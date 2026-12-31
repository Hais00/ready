# Contatori disponibili per GPU e driver

Ready costruisce la lista dai risultati della scheda acquisita da OpenPCI. La disponibilità dipende dal modello, dal firmware, dalla versione del driver e dai permessi. I nomi dei modelli servono a identificare la scheda nella schermata. Non determinano quali caselle mostrare.

## Cosa cerca Ready

La tabella indica le fonti che Ready sa interrogare. Una voce indicata in tabella compare nell’interfaccia soltanto se la lettura corrispondente riesce. Un trattino indica che questo backend di Ready non ha un lettore per quella voce.

| Contatore | NVIDIA, NVML | AMD, amdgpu | Apple, sensori del Mac |
|---|---|---|---|
| Carico GPU | Utilizzo GPU | `gpu_busy_percent` | IOAccelerator |
| Carico memoria | Utilizzo memoria | `mem_busy_percent` | — |
| Frequenze core e memoria | Clock attuali e massimi | `freq*_input`, livelli DPM attivi e massimi esposti | Frequenza GPU da IOReport |
| Clock shader e video | Valori attuali e massimi se disponibili | — | — |
| Temperatura GPU | Sensore GPU | Canale edge | HID o sensori di sistema |
| Hotspot | — | Canale junction | — |
| Temperatura VRAM | Campo NVML 82 con esito individuale | Canale mem | — |
| Soglie termiche | Rallentamento, spegnimento, massimo core e memoria | Soglie critiche ed emergenza sui canali corretti | Stato termico complessivo |
| Potenza | Consumo e limite effettivo | Media, istantanea e limite se distinti | Potenza GPU se leggibile |
| Energia | Totale dall’inizializzazione del driver | — | — |
| Tensione | — | `in0_input` | — |
| Ventole | Numero, RPM, percentuale e obiettivo per ventola | RPM e PWM trovati, obiettivo in RPM | Ventola del Mac se presente |
| Memoria dedicata | VRAM usata, totale, percentuale, riservata con API v2 | VRAM usata, totale e percentuale | Memoria di sistema unificata |
| Memoria accessibile alla CPU | BAR1 usata e totale | VRAM visibile usata e totale | — |
| GTT | — | Memoria di sistema GPU usata e totale | — |
| Collegamento PCIe | Generazione e larghezza attuali e massime | Attributi PCIe correnti e massimi | — |
| Traffico PCIe | TX e RX separati | `pcie_bw` quando contiene contatori e dimensione del payload validi | — |
| Ritrasmissioni PCIe | Contatore replay | — | — |
| Video | Utilizzo encoder e decoder | — | — |
| Stato e limiti | P-state e motivo di limitazione dei clock | — | — |

I contatori di codifica hardware e il tempo ENC di PyroWave misurano attività diverse. Le letture PCIe provengono dal dispositivo visto dal driver, senza misurare la saturazione dell’intero collegamento Thunderbolt. La memoria è espressa in MiB e il traffico in MiB/s. La percentuale VRAM richiede un totale positivo e una lettura dell’uso nello stesso profilo.

## Comportamento della schermata e dell’HUD

| Situazione | Comportamento |
|---|---|
| Prima acquisizione | Ready interroga il driver già inizializzato e pubblica il profilo nella libreria. La scheda non viene acquisita una seconda volta. |
| Schede diverse con lo stesso ID PCI | Ogni nuova acquisizione parte dai risultati della propria scheda. La chiusura tardiva del proprietario precedente non azzera il nuovo profilo. |
| Solo alcuni sensori disponibili | Menu sensori, widget e HUD usano lo stesso filtro sul Mac e in Qt. Una sezione vuota scompare, mentre la selezione resta salvata per le schede compatibili. |
| Lettura valida pari a zero | Mostra zero anche per carico, ventole ferme e P0. Gli RPM hanno precedenza sul duty cycle. Se ci sono entrambi è possibile scegliere anche la percentuale. |
| Errore temporaneo dopo una lettura valida | Mantiene l’ultimo numero buono e riprova la lettura selezionata. Dopo 6 secondi senza una lettura riuscita compare il trattino. Un’altra partita riparte da zero. |
| Menu di Ready aperto sopra il gioco | L’HUD è nascosto ma continua a chiedere i suoi contatori, così al ritorno i numeri ci sono già. |
| Contatori appena scelti | Il motore non aspetta la fine del giro: legge subito quelli senza valore, a 50 ms uno dall’altro su NVIDIA e tutti insieme su AMD. |
| Funzione assente, errore permanente o modello incompatibile | Il contatore non compare. La disponibilità di una funzione NVML da sola non è sufficiente. |
| Scheda senza sensori termici | Gli altri gruppi restano disponibili. Su AMD il nodo hwmon è riconosciuto dal nome del driver. |
| Nessuna GPU esterna attiva | Si possono continuare a usare i dati del Mac e del processo. Una nuova partita non eredita numeri dalla precedente. |
| Wine ARM64 e Linux x64 | Le selezioni sono tradotte nella stessa maschera di sensori. Le funzioni di controllo termico restano indipendenti dall’HUD. |
| Monitor diretto | I flip del gioco alimentano OUT FPS. I tempi del codec e gli scarti Metal sono nascosti. |
| Framebuffer sul Mac | I tempi di uscita Metal rimangono disponibili. Non compaiono bitrate e codifica PyroWave. |
| PyroWave | Le misure del codec e del bitrate si aggiungono alle due serie di frame. |
| GPU Apple | I dati GPU provengono dai sensori del Mac. Il profilo DXMT non usa NVML o amdgpu. |
| Backend precedente | Il lettore riconosce le letture finite dei 36 canali originali. Serve il backend aggiornato per scoprire anche i sensori non selezionati. |

La prima versione del catalogo usa 56 posizioni, comprese le sorgenti per valori derivati e un massimo di quattro canali ventola. Non espone sensori proprietari arbitrari, registri non documentati o qualsiasi attributo di scrittura del driver.

## Costo e verifica

Il profilo e la richiesta occupano parole libere nel blocco telemetria v4. L’ABI mantiene dimensione del file e posizioni delle serie temporali. Il driver rileva i canali durante l’acquisizione e il thread di campionamento legge i gruppi scelti. Le uscite della stessa chiamata NVML sono raggruppate. La selezione iniziale distribuisce cinque gruppi su circa due secondi, senza interrogazioni sul percorso di presentazione. Su AMD una lettura di `pcie_bw` può occupare il campionatore per un secondo. La selezione dei soli FPS evita le letture periodiche dell’HUD. Restano separati la scansione iniziale, la protezione termica dei profili di tuning, i marcatori Vulkan facoltativi e i diagnostici espliciti.

Con `READY_HUD_VERIFY=1` controllare `READY_GPU_INVENTORY` all’avvio e `READY_GPU_SENSORS` alla fine del campionamento NVIDIA. I profili di test usano maschere sintetiche per canali mancanti, parziali e intermittenti. Per ripetere i controlli CPU su macOS usare una cartella temporanea privata in `T`.

~~~sh
clang -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -IEngine/Backend/src -ISources/ReadyTelemetry/include \
  Engine/Backend/tests/gpu_sensors_test.c Engine/Backend/src/ready_gpu_sensors.c \
  Sources/ReadyTelemetry/ReadyTelemetry.c -o "$T/sensors"
"$T/sensors"
swift test --filter GPUCounterTests
swift test --filter GPUServiceTelemetryTests
swift test --filter ResidentAtlasTests
~~~

Riferimenti tecnici consultati per le interfacce di sola lettura [NVML 620, funzioni per dispositivo](https://docs.nvidia.com/deploy/nvml-api/620/api/group__nvmlDeviceQueries.html), [esito delle singole letture NVML](https://docs.nvidia.com/deploy/nvml-api/620/api/structnvmlFieldValue__t.html) e [hwmon amdgpu](https://docs.kernel.org/gpu/amdgpu/thermal.html).

## Verifica su Mac M4 del 14 dicembre 2026

Con una RTX 2080 Ti (10de:1e07, driver 620.85.02) la libreria residente ha restituito la maschera `0x38e7fffcccecff`. I **40 canali validi** diventano **39 voci selezionabili**. Generazione e larghezza PCIe formano una voce per il collegamento corrente e una per il massimo. La percentuale della VRAM viene calcolata dai due contatori in MiB. Il rilevamento iniziale non ha riportato errori temporanei.

| Sezione | Voci presenti nella prova |
|---|---|
| Attività e frequenze | Carico, quattro clock e relativi massimi, codifica e decodifica, P-state e motivo del limite |
| Temperature e consumi | Temperatura GPU, soglie di rallentamento e spegnimento, limite termico GPU, potenza, limite ed energia |
| Memoria e PCIe | VRAM usata, totale, riservata e in percentuale, carico memoria, BAR1 usata e totale, collegamento corrente e massimo, RX, TX e ritrasmissioni |
| Ventole | Numero di ventole, RPM, percentuale e obiettivo separati per entrambe |

Questa scheda non ha fornito hotspot, temperatura e limite termico della memoria, tensione o GTT. Su AMD sono state eseguite prove CPU con tre configurazioni di sysfs e hwmon. Nessuna scheda AMD era collegata a questo Mac.

La prova di trasferimento sul proprietario ha restituito `52445931`, completato 120 frame della libreria e rilasciato OpenPCI. Una sessione mista PyroWave con D3D11 Linux, Vulkan Darwin e D3D12 Linux ha prodotto 120 frame e 118 intervalli GPU per ciascun programma. Sul display virtuale di Condivisione schermo la prova non ha potuto convalidare gli FPS mostrati. Anche un programma Metal separato, con una finestra visibile, ha ricevuto 60 callback su 60 con tempo zero senza errori di esecuzione. Otto o più callback senza un orologio di uscita utilizzabile sospendono le statistiche di uscita dipendenti dal tempo. Il contatore senza timestamp resta distinto dai fotogrammi confermati sullo schermo.

Per riprodurre la scansione, usa una libreria di test privata contenente almeno due elementi selezionabili. Attendi sempre la chiusura del proprietario prima di scollegare una scheda.

~~~sh
python3 -B Engine/LinuxWine/test_resident.py --app "$APP" --data-root "$CATALOG" --vendor nvidia --offscreen --sensors
~~~

Per verificare le voci disponibili senza acquisire la scheda, passa alla sola anteprima il testo successivo a `gpu-sensors` nel registro di una scansione. La schermata usa il profilo registrato e il file `gpu-counters.json` elenca le voci. I valori mostrati nelle altre anteprime sono sintetici.

~~~sh
READY_PREVIEW_GPU_PROFILE="v1 4318 7687 nvidia-620.85.02 16017685339761919 0" \
  "$APP/Contents/MacOS/ReadyEngine" --data-root "$T/data" --performance-overlay-preview "$T/preview" --skip-permission-setup
~~~
