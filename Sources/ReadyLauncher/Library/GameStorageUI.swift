// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func requestGameStoragePlan(game:Game,variant:GameVariant,preview:Bool=false,completion:@escaping(GameStorageInfo,[String:JSONValue]?,String?)->Void){
    let profile=state.activeProfile
    var options:[String:Any]=["gameID":game.storeID,"platform":variant.platform.rawValue,"branch":"public","language":game.store == .steam ? "english":"en","architecture":"64","includeDLC":false]
    if game.store != .steam{options["metadata"]=game.metadata?.mapValues{$0.foundation} ?? [:]}
    let receive:([String:Any])->Void={ [weak self]event in
      MainActor.assumeIsolated{
        guard let self,self.state.activeProfile==profile else{return}
        guard ["result","error"].contains(event["type"]as?String ?? "")else{return}
        if let plan=event["plan"]as?[String:Any],let bytes=try?JSONSerialization.data(withJSONObject:plan),let metadata=try?JSONDecoder().decode([String:JSONValue].self,from:bytes){
          var info=GameStorageInfo(metadata:metadata,platform:variant.platform)
          if info.hasSize,let index=self.state.games.firstIndex(where:{$0.id==game.id}){
            var all=[String:JSONValue]();if case .object(let old)=self.state.games[index].metadata?["platformSizes"]{all=old}
            // Account binding belongs only to the request that admitted this job.
            all[variant.platform.rawValue] = .object(metadata.filter { $0.key != "accountDigest" })
            if self.state.games[index].metadata==nil{self.state.games[index].metadata=[:]}
            self.state.games[index].metadata?["platformSizes"] = .object(all)
            if var current=self.state.games[index].metadata{GameStorageDisplayCache.remember(in:&current);self.state.games[index].metadata=current}
            self.repository.saveAsync(self.state){_ in}
          }
          // A transient authorization/metadata failure must not erase useful
          // catalog estimates. Its status and verification remain failed.
          if !info.hasSize{
            let current=self.state.games.first(where:{$0.id==game.id}) ?? game
            let cached=GameStorageDisplayCache.info(metadata:current.metadata ?? [:],platform:variant.platform)
            info.installedBytes=cached.installedBytes;info.downloadBytes=cached.downloadBytes;info.requiredBytes=cached.requiredBytes
          }
          let authorizationError = info.reason.flatMap {
            ["authentication_required", "not_online", "auth_required", "credentials_missing"].contains($0) ? $0 : nil
          }
          completion(info,preview ? nil:metadata,authorizationError)
        }else{
          let code=event["code"]as?String ?? "size_unavailable"
          completion(GameStorageDisplayCache.info(metadata:game.metadata ?? [:],platform:variant.platform),nil,code)
        }
      }
    }
    if game.store == .steam{
      if steamNetwork==nil{configureSteamNetwork()}
      guard let network=steamNetwork,network.state.online,network.accountReadyForGame()else{completion(GameStorageDisplayCache.info(metadata:game.metadata ?? [:],platform:variant.platform),nil,"authentication_required");return}
      network.request(preview ? "install_size_overview":"install_size_plan",options:options,event:receive)
    }else if game.store != .local{storeClient.request(operation:"install_size_plan",store:game.store,profile:profile,options:options,event:receive)}
    else{completion(GameStorageInfo(),nil,"local_import_only")}
  }
  @MainActor func refreshGameStorageDetails(){
    guard let view=gameDetailView,let id=gameDetailID,let variant=view.selectedVariant else{return}
    let (targetGame, targetVariant) = GameDeduplication.resolveLaunchTarget(for: id, variant: variant, in: state.games)
    guard let game = targetGame ?? state.games.first(where:{$0.id==id}) else{return}
    let actualVariant = targetVariant ?? variant
    let profile=state.activeProfile,epoch=UUID();gameStorageRequest=epoch
    let configured=state.configured(game),info=GameStorageDisplayCache.info(metadata:game.metadata ?? [:],platform:actualVariant.platform)
    view.updateStorage(variantID:variant.id,installedBytes:info.installedBytes,downloadBytes:info.downloadBytes,location:actualVariant.installationRoot,requiredBytes:info.requiredBytes)
    if actualVariant.installed{
      gameStorageSizes.measure(game:configured,variant:actualVariant){[weak self,weak view]bytes in
        MainActor.assumeIsolated{guard let self,let view,self.gameDetailView===view,self.gameStorageRequest==epoch,self.state.activeProfile==profile else{return};view.updateStorage(variantID:variant.id,installedBytes:bytes ?? info.installedBytes,downloadBytes:info.downloadBytes,location:actualVariant.installationRoot,requiredBytes:info.requiredBytes)}
      }
    }else if game.store != .local,(game.store != .steam || steamNetwork?.state.online==true){
      requestGameStoragePlan(game:configured,variant:actualVariant,preview:true){[weak self,weak view]size,_,_ in
        guard let self,let view,self.gameDetailView===view,self.gameStorageRequest==epoch,self.state.activeProfile==profile else{return}
        view.updateStorage(variantID:variant.id,installedBytes:size.installedBytes,downloadBytes:size.downloadBytes,requiredBytes:size.requiredBytes)
      }
    }
  }
  @MainActor func showGameInstallation(index:Int,variant:GameVariant,showDownloads:Bool=true){
    guard !maintenanceInProgress,session?.running != true,pendingLaunch==nil,state.games.indices.contains(index)else{return}
    let game=state.configured(state.games[index]),profile=state.activeProfile
    guard !variant.installed,game.profileIDs==nil || game.profileIDs!.contains(profile)else{return}
    beginPage(.utility);gameDetailView=nil;gameDetailID=nil
    let reopen:()->Void={[weak self]in
      MainActor.assumeIsolated{
        guard let self,self.state.activeProfile==profile,let i=self.state.games.firstIndex(where:{$0.id==game.id})else{return}
        self.showGameInstallation(index:i,variant:variant,showDownloads:showDownloads)
      }
    }
    pageReopening=reopen
    let id=UUID(),view=GameInstallationView(game:game,variant:variant);installationPickerID=id;installationPickerView=view
    var options=[GameInstallationOption](),selected:UUID?,info=GameStorageDisplayCache.info(metadata:game.metadata ?? [:],platform:variant.platform),loading=true,planUsable=false,authRequired=false,message:String?
    var installationGame=game,installationPlan:[String:JSONValue]?,planRequest=UUID(),installationStarted=false
    let valid:()->Bool={ [weak self,weak view] in guard let self,let view else{return false};return self.installationPickerID==id && self.state.activeProfile==profile && self.installationPickerView===view && self.session?.running != true}
    let render:()->Void={ [weak view] in guard valid(),let view else{return};view.update(options:options,selected:selected,info:info,loading:loading,message:message,canInstall:planUsable,authorizationRequired:authRequired)}
    let back={ [weak self]in guard let self else{return};self.installationPickerView=nil;self.installationPickerID=nil;self.showGameDetails(id:game.id)}
    view.onCancel=back
    view.onLibraryChanged={value in selected=value;render()}
    view.onManage={[weak self]in
      guard let self,valid()else{return};self.installationPickerView=nil;self.installationPickerID=nil
      self.showStorageSettings(returnToGameID:game.id,onReturn:reopen)
    }
    let calculate:()->Void={ [weak self] in
      guard let self,valid(),!installationStarted else{return};let request=UUID();planRequest=request;loading=true;planUsable=false;installationPlan=nil;message=nil;render()
      self.requestGameStoragePlan(game:game,variant:variant){size,selection,code in
        guard valid(),planRequest==request else{return};loading=false;info=size;authRequired=["authentication_required","not_online","auth_required","credentials_missing"].contains(code ?? "")
        planUsable=code==nil && size.installedBytes != nil && size.verified && size.status=="available"
        if game.store == .steam || game.store == .epic{planUsable = planUsable && selection?["verified"] == .bool(true) && selection?["platform"] == .string(variant.platform.rawValue)}
        if planUsable{installationPlan=selection}
        if planUsable,let current=self.state.games.first(where:{$0.id==game.id}){installationGame=self.state.configured(current)}
        if let code{message=authRequired ? loc("Accedi allo store per verificare dimensione e installazione."):loc("Dimensione non verificata: ricalcola quando lo store è disponibile (%1$@).", "\(code)")}
        else if !planUsable{
          let reason=size.reason ?? size.status
          switch reason{
          case "ownership_unavailable","ownership_package_missing","ownership_package_invalid_id","ownership_package_response_incomplete":message=loc("Lo store non ha completato la lettura delle licenze. Questo non significa che il gioco non sia acquistato. Riprova il calcolo (%1$@).", "\(reason)")
          case "size_plan_timeout":message=loc("Lo store non ha completato il calcolo in tempo. Riprova quando la connessione è stabile.")
          case "depot_access_unconfirmed":message=loc("Lo store non ha confermato l’accesso ai contenuti di questa versione. Riprova il calcolo con l’account proprietario.")
          case "platform_unavailable":message=loc("Lo store non pubblica questa versione per la piattaforma selezionata.")
          default:message=loc("Il piano di installazione non è ancora verificato (%1$@). Riprova il calcolo.", "\(reason)")
          }
        }
        render()
      }
    }
    view.onPlan={[weak self]in
      guard let self,valid()else{return}
      if authRequired,(game.store == .steam || game.store == .epic){
        self.installationPickerView=nil;self.installationPickerID=nil
        self.steamLaunchContinuation={[weak self]in guard let self,let i=self.state.games.firstIndex(where:{$0.id==game.id})else{return};self.showGameInstallation(index:i,variant:variant,showDownloads:showDownloads)}
        self.steamLaunchCancellation=back;if game.store == .epic{self.showEpicAccount()}else{self.showSteamAccount()}
      }else if authRequired{self.connectStore()}
      else{calculate()}
    }
    view.onInstall={[weak self,weak view]in
      let nativeEpicQueue = game.store == .epic
      let nativeSteamQueue = game.store == .steam
      let reservationBytes = (nativeEpicQueue || nativeSteamQueue) ? info.requiredBytes : info.reservationBytes
      guard let self,let view,valid(),!installationStarted,let selected,planUsable,let bytes=reservationBytes else{return}
      let selectedPlanGame=installationGame,selectedPlan=installationPlan
      if (game.store == .steam || game.store == .epic),self.readyDownloads==nil{self.configureSteamNetwork()}
      let downloads=self.readyDownloads
      if (game.store == .steam || game.store == .epic),downloads==nil{message=loc("Il gestore download non è pronto. Riprova l’installazione.");render();return}
      installationStarted=true
      view.setWorking(loc("Prenotazione dello spazio e verifica della cartella…"))
      let registry=self.storageLibraries
      DispatchQueue.global(qos:.utility).async{
        let result=Result{()->(StorageReservation,URL)in
          let reservation=try registry.reserve(libraryID:selected,store:game.store,gameID:game.storeID,platform:variant.platform,bytes:bytes,profileID:profile,nativeEpicQueue:nativeEpicQueue,nativeSteamQueue:nativeSteamQueue)
          do{return(reservation,try registry.installationURL(for:reservation))}catch{try?registry.release(reservationID:reservation.id);throw error}
        }
        DispatchQueue.main.async{[weak self]in MainActor.assumeIsolated{
          guard let self else{if case .success(let value)=result{try?registry.release(reservationID:value.0.id)};return}
          // A confirmed installation belongs to the profile/queue, not to the
          // page that happened to initiate it. Opening Downloads must not cancel it.
          guard self.state.activeProfile==profile,((game.store != .steam && game.store != .epic) || self.readyDownloads===downloads)else{if case .success(let value)=result{try?registry.release(reservationID:value.0.id)};return}
          switch result{
          case .failure(let error):
            installationStarted=false
            if valid(){loading=false;message=locError(error);render()}else{self.showError(error)}
          case .success(let (reservation,target)):
            if (game.store == .steam || game.store == .epic),let downloads{
              downloads.enqueue(game:selectedPlanGame,variant:variant,installation:target,reservationID:reservation.id,installPlan:selectedPlan){[weak self]result in
                if case .failure=result{DispatchQueue.global(qos:.utility).async{try?registry.release(reservationID:reservation.id)}}
                guard let self,self.state.activeProfile==profile,self.readyDownloads===downloads else{return}
                switch result{
                case .failure(let error):
                  installationStarted=false
                  if valid(){loading=false;message=locError(error);render()}else{self.showError(error)}
                case .success:
                  if valid(){
                    self.installationPickerView=nil;self.installationPickerID=nil
                    if showDownloads{self.showReadyDownloads()}else{self.showGameDetails(id:game.id)}
                  }
                }
              }
            }else{
              if valid(){self.installationPickerView=nil;self.installationPickerID=nil}
              self.performOtherStoreInstallation(game:game,variant:variant,profile:profile,base:target,reservation:reservation)
            }
          }
        }}
      }
    }
    pages.configureNavigation(title:loc("Installazione"),tabs:[],selected:nil,onBack:back)
    pages.present(title:loc("Installa"),message:loc("Scegli una libreria giochi. Le installazioni restano condivise tra profili; ambienti Windows e salvataggi personali rimangono separati."),content:view,actions:[],onCancel:{[weak self]in if self?.installationPickerID==id{self?.installationPickerView=nil;self?.installationPickerID=nil}}){_ in}
    render()
    let registry=storageLibraries
    DispatchQueue.global(qos:.utility).async{
      let result=Result{try registry.installationLibraries()}
      DispatchQueue.main.async{guard valid()else{return};switch result{
      case .success(let values):
        options = values.map { GameInstallationOption(id: $0.id,
          title: $0.library.name + ($0.isDefault ? loc(" · Predefinita") : ""),
          path: $0.library.rootPath, availableBytes: $0.availableBytes, usable: $0.availability == .online,
          issue: $0.availability == .online ? nil : loc("Volume non disponibile o non scrivibile")) }
        selected = values.first { ($0.isDefault || $0.isStandard) && $0.availability == .online }?.id
        render()
        calculate()
      case .failure(let error):loading=false;message=locError(error);render()
      }}
    }
  }
}
