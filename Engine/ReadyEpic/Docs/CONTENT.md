<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Download e aggiornamenti Epic

In **Impostazioni → Archiviazione → Aggiornamenti Epic Games** puoi verificare le
edizioni installate e scegliere se aggiornare i giochi automaticamente. La
scelta iniziale è disattivata. Ready salva la scelta per percorso dati, profilo
e account Epic. Quando è attiva, verifica le build Live ogni 15 minuti mentre è
aperto. Il controllo manuale con l’opzione disattivata mostra la disponibilità
senza accodare download. Durante una partita, un avvio o la sincronizzazione
dei salvataggi, Ready sospende il controllo automatico. I lavori già in coda
rispettano i controlli in **Download** e l’identità dell’account che li ha creati.

Ready confronta Windows e macOS separatamente. Una pubblicazione Epic può
avere un numero apparentemente inferiore della build locale. Ready confronta
le identità come stringhe e seleziona la build Live confermata dallo store.
Le installazioni Windows x64 sono gli stessi contenuti per Wine ARM e Wine
Linux x64. La scelta del motore di gioco e i percorsi dei salvataggi restano
gestiti dal profilo di avvio. Il rapporto EAC usa i file della build verificata
e la voce di avvio dichiarata dal publisher.

## Verifica e pubblicazione

ReadyEpic verifica l’account, l’asset per piattaforma, il titolo di catalogo e
lo SHA-1 del manifest restituito dall’endpoint Epic autorizzato. Il piano della
coda vincola l’account e lo SHA-256 del manifest. ReadyEpic ricontrolla queste
identità prima del download. Ottiene ticket e URL dei chunk quando il publisher
li richiede. I trasferimenti CDN usano HTTPS e verificano l’hash di ciascun
chunk e di ciascun file completo. I chunk necessari sono richiesti in gruppi di
massimo 50 per la firma e scaricati da massimo otto worker con connessioni TLS
riutilizzate per il solo CDN. Ready scrive i file nell’ordine del manifest.
Ticket, segreti e URL firmati rimangono nel trasporto privato.

Per un aggiornamento, Ready confronta i file locali con il manifest della
vecchia build associato al profilo. Se il manifest manca o i file gestiti sono
stati modificati, Ready segnala che l’aggiornamento non può proseguire. Le
installazioni Classic con manifest storico integro e percorso coincidente
possono fornire la baseline. Le prime importazioni Classic potevano registrare
il gioco senza conservare il manifest storico. Se la versione registrata è
ancora quella Live, il controllo automatico può verificare i file in lettura e
conservare il manifest autenticato. Una nuova importazione nativa conserva
il proprio manifest verificato nel profilo.

I file della nuova build sono preparati in una cartella accanto al gioco. Ready
riusa i file e gli intervalli di chunk confermati nella build precedente. Se
il trasferimento viene interrotto, riusa i file di staging il cui hash
corrisponde al manifest. I file locali fuori dal manifest vengono copiati
quando i loro percorsi non entrano in conflitto con la nuova build. Sia il gioco
sia questi file vengono controllati prima della pubblicazione.

Ready verifica la modalità di pubblicazione sul volume. Quando lo scambio di
cartelle è disponibile, come su APFS, pubblica la build in un’operazione
atomica. Su HFS+ Journaled verifica prima che il volume supporti la rinomina
senza sovrascrittura. Registra le identità delle cartelle in un journal
persistente e usa tre rinomine all’interno della stessa cartella padre,
sincronizzando la cartella padre dopo ogni passo. Il percorso del gioco può risultare
temporaneamente assente. I lease condivisi con entrambi i launcher Wine
impediscono l’avvio durante la pubblicazione. Dopo un’interruzione Ready
verifica l’account e recupera la transazione prima dei richiami al manifest e
al CDN. Una collisione con un altro elemento conserva entrambe le copie e il
journal per la ripresa.

Dopo la pubblicazione, l’originale rimane nella cartella
`.ready-epic-update-<id lavoro>` accanto al gioco. La prenotazione richiede
spazio per una build completa in staging, anche quando il trasferimento
effettivo riusa dati locali. I backup non hanno una scadenza automatica.

## Recupero Classic senza manifest storico

Il recupero richiede una scelta esplicita. Il controllo confronta i file
dell’installazione registrata con il manifest Live autenticato. Ready richiede
che l’eseguibile originale Windows x64 coincida con quello dichiarato da
Legendary Classic e con il percorso e lo SHA-256 già fissati nel registro delle
installazioni di Ready. Il recupero si ferma se trova un manifest storico,
anche vuoto, illeggibile o danneggiato.

L’analisi mostra i file diversi o mancanti, i byte da riservare e una stima del
download basata sui chunk effettivamente richiesti. Il piano mantiene al
massimo 32 percorsi di esempio. Ready ricopia soltanto i file che coincidono con
il manifest corrente. La nuova cartella contiene esclusivamente i file della
build Live e Ready conserva tutto l’albero originale, compresi i file assenti
dal manifest corrente. I file precedenti che restano soltanto nell’originale
sono conteggiati separatamente. La conferma vale per l’identità dei file
analizzati, la build, il profilo e l’account. Una modifica concorrente richiede
una nuova analisi.

Il framework accetta `classicRecovery` con `launcherRelativePath` e
`launcherSHA256` in `install_size_plan`. Per `epic_payload_install` accetta anche
l’`installationFingerprint` restituito dal piano, insieme alla build, al digest
del manifest, alla riserva e all’account del lavoro confermato.

## Formati e prove

Il piano di installazione e la ricevuta locale conservano
`declaredPrerequisite` quando il manifest dichiara un prerequisito. Il
campo contiene identificatori, nome, percorso e argomenti dichiarati dal
publisher. Se il percorso identifica un file regolare nel manifest,
`declaredPrerequisite.file` riporta percorso normalizzato, dimensione e
digest dichiarati. Un eventuale installatore deve verificare i byte sulla
copia locale prima dell'esecuzione.
`--verify-epic-windows` include `verifiedPrerequisite` quando la
verifica completa conferma anche il file locale. Il campo contiene
percorso, dimensione e SHA-256 calcolato sui byte dell'installazione.
`dependenciesIncluded` continua a indicare se il piano comprende
l'installazione dei prerequisiti.

## Avvio tramite Epic Games Launcher

La richiesta `launch_info` con `launchMethod: epicDesktop` verifica
l'account Ready e l'edizione Windows selezionata. Restituisce
`launchURI` con namespace, catalogo e artefatto dell'asset autorizzato.
Il chiamante consegna l'URI al protocollo registrato dal client Epic
Games Launcher nel prefisso Windows in cui il titolo è registrato. Il
client ufficiale gestisce la propria sessione, i prerequisiti e l'avvio.
La risposta del framework contiene soltanto i dati di instradamento.
[Protocol Activation di Epic](https://dev.epicgames.com/docs/epic-games-store/protocol-activation)

Ready usa il percorso diretto per le installazioni gestite da ReadyEpic.
L'opzione del framework è disponibile per collaudare un client desktop
installato e autenticato nello stesso prefisso.

## Compatibilità dei manifest

Il port legge manifest BuildPatch binari e JSON storici, chunk ordinari anche
compressi zlib e ticket di download firmati. Contenuti con cifratura BuildPatch,
manifest storici basati su file anziché chunk, symlink, DLC, esecuzione dei
prerequisiti, preload e manifest delta specifici del CDN sono fuori dalla
copertura attuale.
L’aggiornamento incrementale riusa gli intervalli compatibili di chunk a
partire dal manifest precedente verificato.

I protocolli sono riprodotti in codice Ready GPL-3.0-only a partire da
Legendary 0.20.43, la versione bloccata dal bridge Classic. Le fixture
usano un transport sintetico per verificare selezione delle build, integrità,
ticket, ripresa, scambio e conservazione dei file locali senza accesso a Epic.
Il parser JSON rifiuta chiavi duplicate, triplette decimali fuori intervallo,
tabelle chunk incoerenti e parti oltre i limiti dei chunk.
[Lock delle dipendenze](../../../StoreBridge/dependencies.lock.json) ·
[Formati Legendary](https://github.com/Heroic-Games-Launcher/legendary/tree/0.20.43/legendary/models) ·
[Manifest JSON Legendary](https://github.com/Heroic-Games-Launcher/legendary/blob/0.20.43/legendary/models/json_manifest.py) ·
[Servizi Legendary](https://github.com/Heroic-Games-Launcher/legendary/blob/0.20.43/legendary/api/egs.py)
