// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import AppKit
import LauncherCore

extension AppDelegate {
  @MainActor func configureStorageDownloads(_ downloads:ReadyDownloads){
    let repository=storageLibraries,profile=downloads.profile,restoreStarted=Date()
    let nativeEpicQueue = ReadyEpicBackendSelector.isNativeABICompatible
    let nativeSteamQueue = ReadySteamBackendSelector.isNativeAvailable
    downloads.registerPrepared={ [weak self]job,done in
      guard let self else{done(LauncherError.failed(loc("Installazione annullata.")));return}
      self.storageWork.async{
        let result=Result{try Self.bindStorageJob(job,profile:profile,repository:repository)}
        DispatchQueue.main.async{switch result{case .success:done(nil);case .failure(let error):done(error)}}
      }
    }
    downloads.reconcileRestored={ [weak self,weak downloads]jobs,done in
      guard let self else{done();return}
      let otherJobs=self.activeOtherStorageJobs
      self.storageWork.async{
        var rejected=[String]()
        for job in jobs where job.raw["storageReservationID"] != nil{
          do{try Self.bindStorageJob(job,profile:profile,repository:repository)}catch{if !["completed","cancelled"].contains(job.state){rejected.append(job.id)}}
        }
        let active=Set(jobs.filter{!["completed","cancelled"].contains($0.state)}.map(\.id)).union(otherJobs)
        try?repository.reconcile(activeJobIDs:active,releaseUnattached:true,profileID:profile,reservationsCreatedBefore:restoreStarted,nativeEpicQueue:nativeEpicQueue,nativeSteamQueue:nativeSteamQueue)
        DispatchQueue.main.async{
          MainActor.assumeIsolated{
            if let downloads{downloads.blockForStorage(rejected);for id in rejected{downloads.control(id,action:"pause")}}
            done()
          }
        }
      }
    }
  }
  nonisolated private static func bindStorageJob(_ job:ReadyDownloadJob,profile:UUID,repository:StorageLibraryRepository)throws{
    guard let raw=job.raw["storageReservationID"]as?String else{return} // Legacy queue files are retained.
    guard let id=UUID(uuidString:raw),UUID(uuidString:job.raw["profileID"]as?String ?? "")==profile else{throw StorageLibraryFailure.conflict}
    let registry=try repository.load()
    let terminal = job.state == "completed" || job.state == "cancelled"
    guard let reservation=registry.reservations.first(where:{$0.id==id}) else {
      if terminal { return }
      throw StorageLibraryFailure.notFound
    }
    guard reservation.ownerProfileID == profile, reservation.jobID == nil || reservation.jobID == job.id,
      job.store != .steam || (reservation.nativeSteamQueue == true) == (job.raw["nativeSteam"] as? Bool == true),
      registry.installations.contains(where:{$0.id==reservation.installationID && $0.store == job.store && $0.gameID==job.gameID && $0.platform.rawValue==job.platform})
    else { throw StorageLibraryFailure.conflict }
    if job.state == "completed" { try repository.markInstalled(reservationID:id); return }
    if job.state == "cancelled" { try repository.release(reservationID:id); return }
    let expected = try repository.installationURL(for: reservation, create: false).standardizedFileURL
    guard let supplied = job.raw["installDir"] as? String, supplied.hasPrefix("/"),
      expected.path == URL(fileURLWithPath: supplied, isDirectory: true).standardizedFileURL.path
    else { throw StorageLibraryFailure.unsafePath }
    try repository.attachJob(reservationID:id,jobID:job.id)
  }
  @MainActor func handleStorageDownloadProgress(_ jobs:[ReadyDownloadJob],profile:UUID){
    let repository=storageLibraries
    storageWork.async{
      guard let registry=try?repository.load()else{return}
      for job in jobs{
        guard let raw=job.raw["storageReservationID"]as?String,let id=UUID(uuidString:raw),
          let reservation=registry.reservations.first(where:{$0.id==id && $0.ownerProfileID==profile && $0.jobID==job.id}),
          job.store != .steam || (reservation.nativeSteamQueue == true) == (job.raw["nativeSteam"] as? Bool == true),
          registry.installations.contains(where:{$0.id==reservation.installationID && $0.store==job.store && $0.gameID==job.gameID && $0.platform.rawValue==job.platform})
        else { continue }
        if job.state=="completed"{try?repository.markInstalled(reservationID:id)}
        else if job.state=="cancelled"{try?repository.release(reservationID:id)}
        else if let planned=reservation.requestedBytes,let done=job.completed,done>=0{
          let remaining=planned>UInt64(done) ? planned-UInt64(done):0
          if reservation.remainingBytes != remaining{try?repository.updateReservation(id:id,remainingBytes:remaining)}
        }
      }
    }
  }
}
