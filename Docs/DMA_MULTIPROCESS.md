# Ready · laboratorio DMA e multiprocesso

**Picco simulato di 465,8125 MiB e margine minimo netto di 30,1875 MiB** nella sequenza casuale da 16.000 operazioni, con un tetto di 512 MiB e 16 MiB già esclusi dalla disponibilità. Il registro del proprietario e il backend fittizio indipendente concordano su 488.439.808 byte al picco. Al termine ordinario restano zero registrazioni. La prova aritmetica separata arriva esattamente al limite di ammissione di 2.047 MiB, riserva compresa. Non alloca fisicamente quei byte.

**Il consumo reale del DART resta sconosciuto.** La versione dell’interfaccia analizzata comunica budget software, slot e copertura dei segmenti. Non fornisce un limite superiore documentato delle risorse interne impiegate per preparazione, protezioni e frammentazione. La prima serie descritta qui è esclusivamente CPU. I [risultati successivi su LKL condiviso, RTX e libreria Qt](SHARED_LKL.md) distinguono il lavoro sul proprietario fisico da quello eseguito nei client.

## Stato dell'integrazione

La protezione DMA è nel percorso comune. Il caricamento degli ICD nei client è un esperimento isolato. La configurazione Apple e il percorso residente Linux x64 restano disponibili. Le modifiche non abilitano un secondo proprietario. Il trasporto Vulkan tra un Wine ARM64 e la libreria, misurato qui in origine, è stato tolto: un titolo Wine ARM64 apre la scheda dal proprio processo ([SHARED_LKL](SHARED_LKL.md)).

## Audit prima delle modifiche

Base `a417e87db2af479447405712b529b479d6372f23`, coincidente con origin/engine/in-process al fetch del 16 dicembre. Mac mini M4, 16 GiB, macOS 27.0 26A428, Xcode 27.2 27B52, SDK 27.2, Thunderbolt Razer 40 Gb/s, NVIDIA 10de:1e07 libera, AMD assente. La velocità negoziata PCIe sotto carico richiede una misura dedicata. Pagina host ordinaria 16 KiB, motore di sviluppo firmato verificato a 4 KiB, LKL 64 KiB, granulo DMA dinamico 16 KiB.

Le ricette fissano Linux 6.12 LKL c4d0895 con grafica Linux 7.3.8, NVIDIA 620.85.02 (GSP tu10x dal pacchetto della stessa versione), linux-firmware AMD f567178d, Vulkan Headers 1.4.366, Wine Darwin 42c95e67 con FEX 25dc8d3a, Wine Linux d532071c (preview 42c95e67), LKD 624ffd0c e FEX ea5cd565. Sono revisioni di sorgente. Mesa RADV 26.3.1 e libdrm 2.4.134 sono le revisioni della ricetta. Il firmware caricato sul dispositivo e la versione del modulo kernel effettivamente in esecuzione non sono stati rilevati.

| Operazione | Processo e thread | Durata, copia e sincronizzazione | Rilascio |
|---|---|---|---|
| Memoria | ICD ELF AArch64 nel proprietario, thread chiamante, CPU LKL seriale, PCI map_page | shim_open/openat, dup e fcntl distinguono fd host e LKL. shim_ioctl passa strutture locali. shim_mmap64 registra VA per classe. os_descriptor_adopt copia e crea alias nello stesso task. Finestra VA utente LKL di 2 GiB indipendente dalla RAM e dal DMA. | elf_munmap, rilascio del descrittore, unmap DMA dopo uso, ritiro attestato. La VRAM locale non è una mappa bus della RAM. |
| Draw Linux | Wine Linux x64/FEX, thunk ReadyLinuxResident → dispatcher diretto oppure ReadyLinuxChild su socket autenticato | LKD controlla gli intervalli guest, un processo separato usa callback di memoria nel suo spazio. LKL esegue il kernel dei driver nel proprietario. | LKD conserva famiglia e supervisore privato fino alla fine del guest e di wineserver. |
| Submit | Worker del decoder → thread Qt del proprietario | Traduce gli handle, copia liste e sincronizza mappe coerenti prima di inviare la coda. Rimangono confronti con baseline e copie. | Segnalazione fence e lettura dei risultati. Le immagini trattenute hanno durata separata. |
| Attesa | Thread chiamante e worker dedicato allo stream | waitDriver sospende il lock del decoder durante le attese limitate. Il driver usa syscall, poll, eventfd e ioctl nel dominio locale. sync dopo il successo limita il readback agli intervalli dimostrabili. | Risveglio, timeout o cancellazione. Una coda bloccata dal thread UI non garantirebbe progresso. |
| Frame | WSI virtuale, coda Qt, compositore e worker di uscita | La chiamata present attende il passaggio all'owner. Immagine campionata o scanout. Il ritorno al Mac usa copie framebuffer oppure codifica, trasferimento e decodifica PyroWave. | Accettazione logica, fine lettura encoder, timestamp Metal positivo o flip KMS completato sono eventi diversi. |

La RAM dinamica iniziale di 4096 MiB produceva un obiettivo software di 5120 MiB. Il campo 5 di QueryProtocol è il budget della sessione (default ABI 512 MiB), il campo 4 conta gli slot. Il DEXT ispezionato somma le lunghezze richieste e può rifiutare anche prima di esaurirle. L'ABI non pubblica la mappa dell'apertura né una garanzia sul costo delle guardie. La variabile di capacità poteva attivare il probe anche con il valore testuale 0. La tabella di map_page scorreva fino a 4096 elementi e ritirava in massa i blocchi inattivi. Il riallineamento poteva far crescere la richiesta e il cursore IOVA senza un nuovo controllo di overflow.

I quattro controlli CPU iniziali sono passati con il registro Vulkan fissato. Le durate di CPU, driver, attesa, presentazione e trasferimento fisico non sono deducibili dall'audit statico.
## Proprietà e limiti

```text
Wine Linux x86-64 + FEX + LKD
  thunk locale o IPC del figlio
            │
decoder e tabella handle per processo
            │
proprietario Ready e coda sincronizzata
libreria Qt · overlay · presentazione · display
            │
ICD AArch64 · un LKL · un driver kernel
            │
   un registro OpenPCI → DEXT
```

LKL è il kernel Linux AArch64 che ospita i servizi dei driver. LKD fornisce l'ambiente Linux del guest x86-64. Il laboratorio prova anche un’altra collocazione dell'ICD, dentro ciascun processo Darwin, senza spostare il kernel né il controllo dell’uscita.

La finestra utente LKL `[0x7000000000, 0x7080000000)` è un intervallo **virtuale** da 2 GiB. La RAM Linux comincia al suo limite superiore. La VRAM è memoria della scheda. Nessuna di queste dimensioni misura l'apertura DMA. La chiave IOVA di una registrazione identifica la richiesta. L'indirizzo bus restituito dal DEXT determina il trasferimento. Le VA Darwin, Linux e GPU restano in domini distinti.

### Ammissione

[ready_dma_policy.h](../Engine/Backend/src/ready_dma_policy.h) fissa la politica. [ready_openpci.c](../Engine/Backend/src/ready_openpci.c) mantiene l'unico elenco fisico di registrazioni e prenotazioni. L'interfaccia inclusa è [OpenPCI 1.30](../Engine/Backend/openpci/extgpu/extgpu_driver_abi.h), con un massimo ABI di 4.096 slot. Per l'audit del DEXT è stato letto il sorgente esterno `VFIOUserPCIDriver.cpp`, SHA-256 `5bdb6bb67ac2b84b0524dd48c224f1410a933a116c212e6ada71a2f9b216ed97`. Non è stato modificato né distribuito.

```text
MiB         = 1 048 576 byte
limite      = min(2 147 483 648, 2 146 435 072, budget_DEXT, limite_locale)
riserva     = ceil(limite / 32)
granulo     = 16 384 byte
addebito    = arrotonda_in_alto((base % granulo) + dimensione, granulo) + 2 × granulo
disponibile = limite − riserva
ammetti     = usato ≤ disponibile
              e addebito ≤ disponibile − usato
              e slot_occupati < slot_massimi
```

La riserva del 3,125% e le due guardie sono ipotesi prudenziali, esposte e riproducibili. Il codice non deduce il costo fisico dal successo della registrazione. Il DEXT può rifiutare una richiesta già ammessa localmente. La decisione del DEXT prevale. L'unico aumento è quello iniziale, prima di ogni registrazione. In assenza del selettore resta il limite locale. Un esito ambiguo ferma le ammissioni.

Il proprietario viene riservato prima di `Claim`. Il mutex del dispositivo serializza prenotazione, operazione sul driver e conversione o rollback. Anche lo spaziatore temporaneo, un import host, il ricambio dei buffer e ogni intervallo cresciuto per riallineamento passano dalla stessa funzione. L'intervallo restituito deve essere contiguo, coprire esattamente i byte richiesti e conservare l'offset di pagina. Nessun arrotondamento dell'indirizzo bus. Un riferimento in più sullo stesso oggetto non consuma un altro intervallo. Una seconda registrazione delle stesse pagine riceve un addebito indipendente.

L’API `ready_linux_gpu_dma_status_v1` consente di leggere generazione, budget DEXT, limite locale, riserva, byte utili e addebitati, massimo, slot, rifiuti, ritiri e stato incerto. Usa solo tentativi di lock, senza entrare nella CPU LKL. `OPCI_E_BUSY` significa campione assente. `OPCI_E_NOT_CLAIMED` indica che la vista del proprietario è chiusa.

### Configurazione

| Ingresso | Regola |
|---|---|
| `READY_DMA_DYNAMIC` | 0 o 1, di base 1. Con 0 tutta la RAM deve essere registrabile. |
| `READY_LINUX_GPU_MEM_MB` | 256–4.096 MiB entro la riserva prevista dall’host. Default 4.096 dinamico, 1.024 statico. Il limite DMA non taglia la RAM virtuale a 2 GiB. |
| `READY_LINUX_GPU_DMA_BUDGET_MB` | Da 1 a 2.047 MiB. La finestra e la riserva devono entrare. È il tetto chiesto alla DEXT, di base 2.047. |
| `READY_LINUX_GPU_DMA_WINDOW_MB` | Almeno 128 MiB. In dinamico deve essere pari e non superare la RAM. In statico coincide con la RAM. |
| `READY_DMA_BUS_ALIGN_KB` | Potenza di due tra 64 e 2.048 KiB. La RAM dinamica di amdgpu usa questo allineamento anche per i blocchi da 2 MiB. NVIDIA UVM mantiene 2 MiB per le richieste di almeno 2 MiB con indirizzo allineato a 2 MiB. |
| `READY_AMD_GTT_MB` | Da 256 MiB al massimo calcolato dopo la negoziazione. GTT è un obiettivo di allocazione. Le pagine vengono conteggiate quando sono registrate. |
| Riga del kernel | Una riga completa deve avere un solo `mem=` corrispondente alla RAM prevista. I parametri aggiuntivi non possono sostituirla. Controlli anche su duplicati, dimensione del comando, unità, segni, overflow e GTT discordante. |
| Diagnostica DMA | I percorsi di `READY_DMA_CAPACITY_PROBE` e `READY_DMA_TIMING_PROBE` sono stati rimossi. Gli eseguibili del banco partono con un ambiente esplicito privo delle due variabili. |

Con RAM dinamica il calcolo GTT toglie la finestra, le guardie, la riserva e un ulteriore sedicesimo del residuo prima di contare blocchi da 2 MiB. A 512 MiB il massimo è 338 MiB. A 2.047 MiB è 1.712 MiB. Il precedente valore di 1.760 MiB non è garantito. Un vecchio profilo generato con il valore standard segue il calcolo aggiornato. Un’impostazione esplicita incompatibile provoca un errore. Un limite basso può ridurre le risorse ammesse o impedire l’avvio di un carico prima accettato.

### Durata, pressione e arresto

[lkl_openpci_bridge.c](../Engine/Backend/src/lkl_openpci_bridge.c) usa la CPU LKL per serializzare i riferimenti. Il kernel deve avere terminato l’uso DMA prima di `unmap`. Il bridge non deduce la fine del lavoro dal tempo trascorso. Solo blocchi RAM senza riferimenti e senza ritiro pendente possono essere recuperati. Il recupero parte dal blocco fermo da più tempo. Entra in pressione sotto 1/16 della disponibilità e ne esce sopra 1/8. Dopo un rifiuto di capacità libera almeno i byte richiesti e riprova, finché resta un blocco fermo: lo spazio può esserci ma a pezzi. Se tutto è in uso, chiede solo le pagine necessarie, senza il blocco da 2 MiB che le contiene. Il riallineamento ha un limite separato di quattro tentativi, ciascuno con un nuovo controllo di costo e copertura.

**Tetto e memoria del Mac.** Ogni sessione chiede 2.047 MiB prima della prima registrazione. Il tetto non occupa memoria: un blocco viene mappato quando Linux lo usa, e solo allora macOS non può usarlo per altro. I blocchi senza riferimenti tornano al Mac dopo 20 secondi, tranne gli ultimi 64 MiB. Dopo 5 secondi se la sessione usa più di tre quarti del tetto, dopo 2 se macOS segnala pressione di memoria. Un blocco in uso non viene mai tolto. Una DEXT che non accetta un altro tetto conserva il proprio.

L'indice per intervalli mantiene un suggerimento verificato e il numero di sovrapposizioni per blocco da 2 MiB. L'assenza certa evita la scansione completa. Se esiste un'altra regione potenzialmente compatibile si torna alla ricerca verificata. La cache non modifica il conteggio fisico.

[ready_dma_leases.inc](../Engine/Backend/src/ready_dma_leases.inc) aggiunge solo nel laboratorio assegnazioni logiche legate a generazione, chiave e numero di serie. La quota si ricalcola sul gruppo attivo e permette di prendere in prestito metà delle altre quote. Il prototipo riserva capacità e uno slot per il progresso. Le quote si applicano anche agli slot piccoli. La morte di un client toglie i riferimenti utente ma mantiene la risorsa fino alla notifica di completamento attesa. Una notifica vecchia non modifica la nuova assegnazione. Le richieste interne del kernel reale non hanno tutte una provenienza ricostruibile per processo. L'attribuzione per client resta sperimentale.

Un rifiuto certo prima della preparazione annulla la prenotazione. Una risposta corta o una copertura parziale richiedono un ritiro confermato. Un risultato negativo ambiguo, una generazione inattesa o un unregister senza conferma mantengono l’addebito. Per un import esterno senza conferma la chiamata interessata resta sospesa per impedire la restituzione all'allocatore. Il lock OpenPCI non resta occupato. Un esito incerto del rilascio complessivo conserva la proprietà e rende incerte tutte le registrazioni residue. È un arresto di sicurezza. Non viene tentato un altro reset per recuperare.

In chiusura ordinaria rimangono il drenaggio del lavoro, lo smontaggio dei moduli, l'arresto LKL, la verifica del bus mastering disabilitato prima degli unmap e il rilascio attestato del gruppo o della funzione. I record lasciati alla procedura di rilascio vengono liberati solo dopo la risposta valida. Non scollegare né spegnere un box posseduto da Ready.
## Servizio LKL e ICD locali

[LKL nel banco](../Engine/Backend/tests/lab_lkl.h) è il kernel effettivo, senza PCI né moduli caricabili, con 256 MiB di RAM e una riserva virtuale aggiuntiva di 64 GiB. La simulazione di capacità è distinta dal kernel. Il kernel non avvia il driver di una scheda. I worker condividono memoria, tabelle FD, UID e gruppo di thread, ma hanno TID diversi. Il test copre apertura, dup, close, riuso, mmap e munmap, poll, eventfd e annullamento. Un worker segnala l'evento mentre l'altro attende.

Il servizio [lab_service.c](../Engine/Backend/tests/lab_service.c) genera due client con `posix_spawn`. Verifica UID, PID del peer fornito dal kernel, eseguibile autorizzato, sfida privata e generazione. Il protocollo a schema fisso assegna ID casuali di risorsa per client. Il numero locale 0 nei due processi non identifica la stessa risorsa. Una cessione esplicita duplica l'evento presso il proprietario. Il client riceve un nuovo ID. Nessun FD LKL viene interpretato come FD Darwin. Le aree condivise di prova sono create dal proprietario, contengono solo dati sintetici e sono verificate a VA diverse. Nessun accesso al task altrui.

Il servizio accetta una lista chiusa di operazioni. Per il driver consente solo interrogazioni di esistenza su nodi scelti dal proprietario. Non riceve percorsi liberi, syscall, ioctl arbitrari, indirizzi GPU, BAR, MMIO, doorbell, callback o handle Vulkan nativi. Le viste create da `os_descriptor_adopt` nel motore ordinario presuppongono lo stesso task. La variante isolata rifiuta prima della conversione ogni ioctl e ogni mapping diverso da una normale allocazione anonima locale. Il controllo del display rimane nel proprietario.

Per AMD andrebbero verificati [render node DRM](https://docs.kernel.org/gpu/drm-uapi.html#render-nodes), GEM, GPUVA, submit e sincronizzazione tramite la [UAPI del driver](https://docs.kernel.org/gpu/driver-uapi.html). Per NVIDIA occorre identificare separatamente il controllo RM, il nodo della scheda e le eventuali richieste UVM. NVML e NVKMS hanno funzioni distinte. Il sorgente dei [moduli kernel pubblici](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/620.85.02) non dimostra il comportamento completo dell'ICD. Un risultato negativo di discovery non autorizza a inventare una risposta.

Per due immagini effettivamente condivise andrebbero controllate sul dispositivo capacità per formato, modificatore e tipo di handle, import ed export di [memoria esterna](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_external_memory_fd.html), [semafori esterni](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_external_semaphore_fd.html), proprietà delle code e durata dei [riferimenti dma-buf](https://docs.kernel.org/driver-api/dma-buf.html). Nessuno di questi contratti è provato dal semplice funzionamento della memoria condivisa Darwin.

### Misurazione LKL

La CPU Linux è una sola. L'hook del banco osserva l'ingresso in `tls_get` subito dopo il successo di `lkl_cpu_get` nella revisione fissata di `arch/lkl/kernel/syscalls.c`. Misura separatamente il tempo fino all'ingresso e il tempo da lì al ritorno della syscall. Quest’ultimo include eventuali sospensioni e uscita dal kernel. Il tempo CPU del thread proviene da `CLOCK_THREAD_CPUTIME_ID`. Le attese sui semafori si sovrappongono a questi valori e non vanno sommate.

Ogni passo di controllo interroga otto volte l’UID immutabile nella generazione, esegue otto poll senza attesa e un `FIONREAD` su una pipe locale. La variante aggregata riusa la query immutabile e interroga insieme gli otto FD. Il risultato mutabile della pipe viene sempre letto. Questo isola il costo di ingresso nel kernel, senza attribuirlo a FEX o al driver di una GPU. Latenza IRQ della scheda, fame di lavoro della GPU e ioctl reali del vendor sono assenti. Nessuna modifica SMP.

Il test VA alloca 192 intervalli virtuali da 4 MiB senza popolamento e ne libera uno su due. Registra occupazione, numero di spazi liberi e intervallo massimo nell'arena di prova. Usa le riserve non sovrascriventi della ricetta. Non allarga la finestra utente e non rimuove mappature altrui.
## Risultati funzionali e limiti

| Profilo o componente | Verificato senza GPU fisica | Mancante |
|---|---|---|
| OpenPCI simulato | Polaris10, Navi10, Navi21 e TU102. Una acquisizione e un rilascio confermato per sessione. La seconda richiesta di proprietà è respinta localmente. | Misura DART attiva, verifica di spegnimento del bus mastering su hardware e comportamento in caso di rimozione reale. |
| AMD, RADV | Due processi arm64 caricano l'ELF, negoziano l'interfaccia 7 e creano istanze Vulkan distinte. `vkEnumeratePhysicalDevices` ritorna successo e conteggio 0. La query di versione locale restituisce 1.4.363 anche dai due Win64 diagnostici. | Nessuna AMD collegata. Manca un render node reale servito in isolamento. Nessun dispositivo logico, submit, fence o readback fisico. |
| NVIDIA, 620.85.02 | La RTX 2080 Ti è stata osservata libera prima del banco. I due loader separati risolvono i simboli ICD. `vk_icdNegotiateLoaderICDInterfaceVersion` restituisce `VK_ERROR_INITIALIZATION_FAILED` (−3) con versione richiesta 7. | Manca il driver kernel in questo LKL isolato. Non è stato creato un VkInstance NVIDIA. Nessuna prova del percorso RM/UVM, di NVML o di NVKMS. |
| Apple | Il profilo Apple rimane compilabile. Verifiche CPU con presenter e dati sintetici. | Nessuna acquisizione Metal, temporizzazione GPU o conferma di visualizzazione fisica. |
| Wine ARM64 Darwin + FEX | Eseguibile di sviluppo separato, firmato e già predisposto, con pagine da 4 KiB. Due figli CPU in sequenza, in parallelo e dopo uscita anticipata del padre. | Non eseguito il rendering DXVK o vkd3d-proton con il nuovo modulo. |
| Wine Linux x64 + FEX + LKD | Host diagnostico da 16 KiB, ricevuta dell'host e pacchetto Wine verificati. Stesse tre prove CPU con due figli Win64. Due processi indipendenti per le query locali. | L'ABI diagnostica v1 non verifica la registrazione di un draw sul nuovo ICD. Nessuna esecuzione integrata v2 a 4 KiB. |
| Fallback Linux v2 | [Prova nativa](../Engine/LinuxWine/tests/native_child_transport.cpp) del trasporto corrente con 80 stream contemporanei. I 16 oltre i 64 slot completano comunque 131.099 byte in entrambe le direzioni. | La prova sostituisce le callback di memoria LKD con due intervalli sintetici controllati. Non certifica le VMA reali del guest. |

La prova Win64 controlla l'identità di padre e figli, il risultato di `WaitForSingleObject`, due checksum e una barriera incrociata nei casi concorrenti. Gli ID locali vengono verificati nel processo di prova. Nei dati esportati rimangono i ruoli e i conteggi. Il launcher per la grafica usa due fixture originali tramite `CreateProcessW`. La scelta del renderer nel motore non dipende dal nome delle fixture.

### Prima operazione mancante

Con loader ELF e ICD locali nei client il primo servizio Linux rifiutato dal client è la syscall 34 (`mkdirat`, `-ENOSYS`) usata dal codice di compatibilità per i metadati privati del processo. È distinta dal primo errore **Vulkan**. La diagnostica non inoltra una creazione arbitraria di directory al kernel condiviso.

Per NVIDIA, fra i percorsi effettivamente richiesti compaiono `/dev/mods`, `/sys/module/nvidia/initstate`, `/proc/driver/nvidia/params` e `/dev/nvidiactl`. Le verifiche nel kernel sintetico restituiscono `-ENOENT`. Queste osservazioni non isolano un singolo file come causa sufficiente di −3. Il banco ordinario arresta il test locale del vendor se la negoziazione fallisce. Non cambia driver e non apre un render node al suo posto.

Per RADV il primo requisito mancante è un adattatore fisico enumerabile nel servizio autorizzato. La prova non attiva alcuna famiglia simulata di RADV. Il nome del profilo del simulatore di budget non viene trasmesso ai client. La verifica TLS separata carica un ELF AArch64 originale ed esercita tre valori thread-local indipendenti.

### Esiti negativi osservati durante lo sviluppo

- Con il layout Mach-O nativo del banco a 16 KiB la riserva virtuale completa ha incontrato collisioni. Anche la riduzione di prova a 4 GiB aggiuntivi ha avuto un rifiuto. Sono state confrontate 48 esecuzioni per layout. Il proprietario del banco usa ora i parametri del linker di Ready, inclusa la versione SDK dichiarata 11.0, con verifica della riserva intera. Il compilatore e gli header sono dell’SDK effettivo 27.2.
- L'eseguibile ad hoc che chiedeva il rientro a 4 KiB è uscito con segnale 9. Anche il loader Darwin usato da solo è uscito con segnale 9. La verifica del motore già firmato ha superato sia il controllo dei 4 KiB sia quello dell'intervallo completo. Nella sandbox bisogna permettere la lettura del percorso reale del solo motore di sviluppo, inclusa la risoluzione dei componenti della directory.
- Con la vecchia ABI del proprietario applicata anche al client diagnostico FEX a 16 KiB, Wine Linux è uscito con codice 159 prima del thunk, anche in assenza di ICD. La configurazione provata usa il layout del proprietario solo dove necessario. Il client FEX usa l’SDK corrente. La modalità x18 cambia al confine con il codice ELF, con salvataggio dello stato iniziale nelle callback. Durante l'indagine è stato osservato un arresto per un doppio cambio di modalità. La correzione evita quella transizione duplicata. Sono state osservate anche uscite 87, incluso un avvio RADV, quando l’inizializzatore ELF ha perso la modalità richiesta. Rimane una limitazione di stabilità. La verifica della modalità rimane attiva.
- L'host v1 con Wine a 16 KiB ha riportato avvisi del preloader e rifiuti `MAP_SHARED` per pagine Linux che condividono la stessa pagina host. I numeri per esecuzione sono nel rapporto. La ricezione del valore di versione non dimostra l’assenza di collisioni per programmi più grandi.
- Un primo runtime locale non aveva la ricevuta TLS corrente. È stato escluso. Il runtime usato per il test Win64 ha superato `verify_wine`. La ricevuta del modulo residente a 4 KiB disponibile localmente faceva invece riferimento a una revisione precedente di `ReadyLinuxChild.inc`. Non è stata adattata manualmente. Il modulo v1 preesistente è stato verificato per firma, hash del binario, due header e identificatore del thunk. Non è una ricostruzione dell'intero albero FEX.

### Esperimento successivo

Prima serve una garanzia documentata e verificabile del DEXT sul massimo costo di una registrazione, inclusi arrotondamenti e spazio non osservabile, oppure una misura del costo riservabile prima della preparazione. Il banco attuale resta CPU. Una volta dimostrato il limite sull'intero percorso, il primo test fisico dovrebbe riguardare un set minimo di risorse simultanee, con un solo proprietario e lettura verificabile dello stato di rilascio. Solo dopo si può misurare il comportamento di due device logici e confrontare fill, copia, fence e readback byte per byte. L'uscita su monitor viene ancora dopo. Il rilascio fisico richiede un riscontro esplicito, non il semplice ritorno del processo.
## Riproduzione

Richiede Python 3.11 o successivo nativo arm64, Xcode e gli input di compilazione locali descritti in [BUILD_READY_STACK](BUILD_READY_STACK.md). Il kernel deve comprendere `kernel/lkl/liblkl.a` e gli header corrispondenti. Servono anche gli output Vulkan, NVIDIA e PyroWave, Qt 6.7.3 con gli header RHI della stessa versione e `ld.lld`. Lavorare solo su output di sviluppo e usare una **nuova** directory privata. Il test non installa un'applicazione.

Dalla radice del repository, con `ENGINE_BUILD` che indica la directory degli output e `QT` il prefisso dell'SDK Qt, questo comando esegue il gruppo CPU senza eGPU.

```sh
WORK="$(mktemp -d)"
python3 -B Scripts/test_multiprocess.py --engine-build "$ENGINE_BUILD" --qt "$QT" \
  --work "$WORK/run" --sanitize
```

Per riprodurre le prove opzionali servono input già disponibili. Il comando non li scarica.

- `MINGW` indica la toolchain LLVM MinGW. Servono `glslangValidator` e `spirv-val` per ricostruire gli shader e i PE originali.
- `LINUX_RUNTIME` contiene `rootfs`, `wine` e `host`. Si controllano la revisione e lo SHA-256 di `fexdarwin-run`, il layout degli eseguibili e le ricevute delle librerie Linux. Il binding del runtime è di sola lettura.
- `ARM_ENGINE` è un artefatto di sviluppo separato `ReadyEngine.app` con supporto cross-architecture e Wine/FEX. La prova verifica firma, ingresso a 4 KiB, mapping del file e riserva VA prima del prefisso. Non usare l'app installata.
- `FEX_V1` indica lo staging diagnostico originale prodotto da `build` in [test_in_process.py](../Engine/LinuxWine/test_in_process.py), con `build/libfexdarwin-run.dylib` e `fexdarwin/src`. La ricetta della versione v1 e quella residente v2 sono distinte. Si ricompilano launcher, client, thunk ELF e PE di prova.
- `RADV` e `NVIDIA` sono i percorsi dei soli ELF locali prodotti o predisposti dalle ricette, rispettivamente `libvulkan_radeon.so` e `libEGL_nvidia.so.620.85.02`. Il secondo richiede le proprie librerie sorelle. Le librerie restano sul Mac. Si può omettere ciascun `--icd` mancante.

La serie completa comprende 24 intervalli di LKL, ciascuno con 10 s di riscaldamento e almeno 60 s di misura. Tenere separati compilazione, controlli con sanitizzatori e misure. Non avviare carichi concorrenti. Una prova incompleta va esclusa e documentata.

```sh
RUN="$WORK/full"
python3 -B Scripts/test_multiprocess.py --engine-build "$ENGINE_BUILD" --qt "$QT" \
  --work "$RUN" --full --sanitize --swift --mingw "$MINGW" --linux "$LINUX_RUNTIME" \
  --darwin "$ARM_ENGINE" --fex-v1 "$FEX_V1" --icd "$RADV" --icd "$NVIDIA"
```

`ReadyLauncher` è il nome del prodotto Swift eseguibile di Ready. Il motore residente carica la stessa interfaccia tramite il prodotto dinamico `ReadyLauncherUI`. Nelle verifiche locali la compilazione è avvenuta in una sandbox esterna senza rete. L'opzione SwiftPM `--disable-sandbox` ha evitato di annidare una seconda sandbox per il manifest, che macOS rifiutava. Le verifiche di firma e hash sono rimaste attive. Il gruppo facoltativo `--swift` compila il prodotto eseguibile sia in debug sia in release e il modulo dinamico in release. Per la sola build di debug dalla radice si usa `swift build --product ReadyLauncher`.

Sono stati eseguiti solo i test Swift con dati sintetici necessari a verificare statistiche, finestre temporali e cambio del proprietario. Usare una home temporanea e un profilo senza rete.

```sh
FILTER='FrameWindowTests/test(ExpiryAndSessionAreIndependent|LiveTailUsesElapsedTimeAndRoundsUp|LiveLowMatchesFullSortAtWindowAndHeapBoundaries|GraphHasOneClockAndPreservesPeakAndLatest|MetalOrderingAndIndependentGPUClock)|GPUCounterTests/test(MissingMetalFeedbackCannotManufactureAnOutputRate|TemporaryFailureAndZeroHaveDifferentMeanings|MasksAndLegacyWriterForBothWineProfiles|InventoryDoesNotSurviveAnotherOwner)|ResidentCountersTests/'
mkdir -m 700 "$WORK/test-home"
env -i HOME="$WORK/test-home" CFFIXED_USER_HOME="$WORK/test-home" PATH=/usr/bin:/bin:/usr/sbin:/sbin \
  TMPDIR="$WORK/" /usr/bin/sandbox-exec -p '(version 1) (allow default) (deny network-outbound (remote ip)) (deny network-inbound (local ip))' \
  swift test --disable-sandbox --scratch-path "$WORK/swift" --filter "$FILTER"
```

Per un singolo gruppo usare `--only dma`, `controls`, `kernel`, `isolation`, `modules`, `swift`, `wine` o `thunks`. Il riproduttore minimo del limite di discovery è `--only isolation` con il solo `--icd` di interesse.

I processi di prova ricevono un ambiente esplicito, un profilo macOS che nega traffico IP e directory temporanee private. Il protocollo usa solo IPC locale. Gli eseguibili di test sono firmati localmente dal linker e verificati con `codesign --verify --strict`. Non sono bundle di distribuzione. Il presenter di prova esporta le sole funzioni richieste per la verifica dei contatori. Le ricevute con hash e le misure sono separate dai binari.

Le procedure [test_owner.py](../Engine/LinuxWine/test_owner.py) e [test_titles.py](../Engine/LinuxWine/test_titles.py) richiedono il modulo residente compatibile e firmato e avviano un percorso grafico reale. Il banco riusa i loro componenti CPU senza avviare tali percorsi. Le prove Win64 generano anche `direct11.exe`, `direct12.exe`, le varianti con dati aggiornati e `triangle.exe`. Il test con `pair.exe` usa solo la modalità `cpu`. La modalità `graphics` resta disponibile per un futuro collaudo autorizzato nel profilo corretto.

### Opzioni e ritorno al comportamento ordinario

| Opzione | Effetto |
|---|---|

Per ritornare alla configurazione ordinaria usare i moduli standard e avviare senza variabili `READY_LAB_*`. Il controllo della capacità e la gestione prudente degli errori rimangono attivi.

### Licenze

Si applicano la [politica di distribuzione](LICENSES.md) e le [attribuzioni del repository](../THIRD_PARTY_NOTICES.md). I programmi di prova sono originali. I file collegati al kernel LKL indicano esplicitamente le condizioni applicabili. Non sono inclusi eseguibili, librerie di terzi, firmware, certificati, moduli di gioco, cache o prefissi.
