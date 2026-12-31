// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import CoreImage
import QuartzCore
import LauncherCore

final class WineCardControllerGate:@unchecked Sendable {
  private let lock=NSLock()
  private var value=false
  /// Set once at startup, called on the thread that changes the gate.
  var onChange:(()->Void)?
  var enabled:Bool{lock.lock();defer{lock.unlock()};return value}
  func set(_ enabled:Bool){lock.lock();value=enabled;lock.unlock();onChange?()}
}

/// The original loading view owns its artwork, title, progress and Cancel.
@MainActor protocol WineLoadingPresentation:AnyObject {
  var wineLoadingView:NSView{get}
  func setWineWindowsVisible(_ visible:Bool)
  func cancelWineLoading()
  func endWineHosting()
}

/// One static blur attached to the real artwork layer, with no replacement
/// backdrop, tint, loading indicator, title or action controls.
@MainActor final class WineArtworkBlur {
  private let soft=CALayer()
  private weak var artwork:CALayer?
  private var imageID:ObjectIdentifier?,epoch=UUID(),visible=false
  func setWindowsVisible(_ visible:Bool,artwork layer:CALayer?){
    self.visible=visible
    guard let layer else{return}
    if artwork !== layer{soft.removeFromSuperlayer();artwork=layer;imageID=nil;soft.contents=nil}
    if soft.superlayer !== layer{soft.name="ready.wine.artwork.blur";soft.masksToBounds=true;soft.opacity=0;layer.addSublayer(soft)}
    layout()
    if let contents=layer.contents,CFGetTypeID(contents as CFTypeRef)==CGImage.typeID {
      let image=contents as! CGImage
      guard ObjectIdentifier(image) != imageID else{animateOpacity();return}
      imageID=ObjectIdentifier(image);let generation=UUID();epoch=generation
      DispatchQueue.global(qos:.userInitiated).async{[weak self]in
        let input=CIImage(cgImage:image),ratio=min(1,960/CGFloat(image.width))
        let small=input.transformed(by:CGAffineTransform(scaleX:ratio,y:ratio))
        let filtered=small.clampedToExtent().applyingFilter("CIGaussianBlur",parameters:[kCIInputRadiusKey:22]).cropped(to:small.extent)
        let result=CIContext(options:[.useSoftwareRenderer:true]).createCGImage(filtered,from:small.extent)
        DispatchQueue.main.async{[weak self]in
          guard let self,self.epoch==generation,self.artwork != nil else{return}
          self.soft.contents=result;self.animateOpacity()
        }
      }
    }
    animateOpacity()
  }
  private func animateOpacity(){
    CATransaction.begin();CATransaction.setAnimationDuration(0.28)
    soft.opacity=visible&&soft.contents != nil ? 1:0
    CATransaction.commit()
  }
  func layout(){
    guard let artwork else{return}
    CATransaction.begin();CATransaction.setDisableActions(true)
    soft.frame=artwork.bounds;soft.contentsGravity=artwork.contentsGravity;soft.contentsRect=artwork.contentsRect;soft.contentsScale=artwork.contentsScale
    CATransaction.commit()
  }
  func finish(){epoch=UUID();visible=false;soft.contents=nil;soft.removeFromSuperlayer();artwork=nil;imageID=nil}
  var snapshot:(blurred:Bool,blurReady:Bool,opacity:Float){(visible,soft.contents != nil,soft.opacity)}
}

/// Keyboard focus only: no selector, buttons, counter or rendered quick bar.
@MainActor final class WineWindowCardNavigation:NSView {
  var onMove:((Int)->Void)?,onEnter:(()->Void)?,onCancel:(()->Void)?
  override var acceptsFirstResponder:Bool{true}
  override func hitTest(_ point:NSPoint)->NSView?{nil}
  init(){super.init(frame:.zero);setAccessibilityLabel(loc("Finestre del gioco. Frecce per cambiare finestra, Invio per interagire."))}
  required init?(coder:NSCoder){fatalError("init(coder:) is not used")}
  func shouldHandleKey(_ event:NSEvent,navigationFocused:Bool)->Bool{
    guard event.type == .keyDown,event.modifierFlags.intersection([.command,.control]).isEmpty else{return false}
    return [UInt16(123),124,125,126].contains(event.keyCode) || navigationFocused
  }
  @discardableResult func handleKey(_ event:NSEvent)->Bool{
    switch event.keyCode{case 123,126:onMove?(-1);case 124,125:onMove?(1);case 36,76,49:onEnter?();case 53:onCancel?();default:return false};return true
  }
  override func keyDown(with event:NSEvent){if !handleKey(event){super.keyDown(with:event)}}
}
