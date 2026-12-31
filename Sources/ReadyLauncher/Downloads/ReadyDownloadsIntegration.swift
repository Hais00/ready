// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func showReadyDownloads(){
    if canvas.section == .downloads,readyDownloadsView != nil,pages.isPresenting{return}
    guard canNavigateInterfaceWhilePlaying else{return}
    if readyDownloads==nil{guard !session.running else{return};configureSteamNetwork()}
    guard let downloads=readyDownloads else{return}
    beginPage(.downloads)
    canvas.artworkCache.resumeForGameInterface()
    let view=ReadyDownloadsView(frame:CGRect(x:0,y:0,width:window.contentView?.bounds.width ?? 1000,height:700),artwork:canvas.artworkCache)
    readyDownloadsView=view
    view.gameForJob={[weak self] job in self?.state.games.first{$0.store==job.store && $0.storeID==job.gameID}}
    view.titleForJob={[weak self] job in self?.state.games.first{$0.store==job.store && $0.storeID==job.gameID}.map{LibraryEntryPresentation.title($0)} ?? job.gameID}
    view.onControl={[weak downloads] id,action in downloads?.control(id,action:action)}
    view.update(downloads.snapshot,histories:downloads.speedHistory,gamePaused:downloads.pausedForGame)
    pages.present(title:"",message:"",content:view,actions:[],onCancel:{[weak self,weak view]in
      guard let self,self.readyDownloadsView===view else{return};self.readyDownloadsView=nil
    }){_ in}
  }
}
