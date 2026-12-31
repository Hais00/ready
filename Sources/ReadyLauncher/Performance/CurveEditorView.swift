// SPDX-License-Identifier: GPL-3.0-only
import AppKit

/// A curve of draggable points (fan speed over temperature, clock over
/// voltage). Points stay ordered on both axes; with `editableCount` a double
/// click adds a point and Option-click removes one.
final class CurveEditorView:NSView {
  var points=[CGPoint](){didSet{needsDisplay=true}}
  var xRange:ClosedRange<Double>=0...100{didSet{needsDisplay=true}}
  var yRange:ClosedRange<Double>=0...100{didSet{needsDisplay=true}}
  var xLabel:(Double)->String={"\(Int($0))"}
  var yLabel:(Double)->String={"\(Int($0))"}
  var editableCount:ClosedRange<Int>?
  /// A live reading drawn as a marker (current temperature and fan speed...).
  var marker:CGPoint?{didSet{needsDisplay=true}}
  /// After a drag ends or a point is added or removed.
  var onChange:(([CGPoint])->Void)?
  var xStep:Double=1,yStep:Double=1
  private var dragged:Int?,hovered:Int?
  private let inset=NSEdgeInsets(top:10,left:44,bottom:22,right:12)
  override var isFlipped:Bool{false}
  override var acceptsFirstResponder:Bool{false}

  private var plot:NSRect{
    NSRect(x:inset.left,y:inset.bottom,width:max(10,bounds.width-inset.left-inset.right),height:max(10,bounds.height-inset.top-inset.bottom))
  }
  private func position(_ p:CGPoint)->NSPoint {
    let r=plot
    let fx=(Double(p.x)-xRange.lowerBound)/max(1e-9,xRange.upperBound-xRange.lowerBound)
    let fy=(Double(p.y)-yRange.lowerBound)/max(1e-9,yRange.upperBound-yRange.lowerBound)
    return NSPoint(x:r.minX+CGFloat(fx)*r.width,y:r.minY+CGFloat(fy)*r.height)
  }
  private func value(_ location:NSPoint)->CGPoint {
    let r=plot
    let x=xRange.lowerBound+Double((location.x-r.minX)/r.width)*(xRange.upperBound-xRange.lowerBound)
    let y=yRange.lowerBound+Double((location.y-r.minY)/r.height)*(yRange.upperBound-yRange.lowerBound)
    return CGPoint(x:(x/xStep).rounded()*xStep,y:(y/yStep).rounded()*yStep)
  }
  private func nearest(_ location:NSPoint)->Int? {
    var best:(Int,CGFloat)?
    for(i,p)in points.enumerated() {
      let q=position(p),d=hypot(q.x-location.x,q.y-location.y)
      if d<12,best==nil || d<best!.1{best=(i,d)}
    }
    return best?.0
  }

  override func updateTrackingAreas() {
    trackingAreas.forEach(removeTrackingArea)
    addTrackingArea(NSTrackingArea(rect:bounds,options:[.mouseMoved,.mouseEnteredAndExited,.activeAlways,.inVisibleRect],owner:self,userInfo:nil))
    super.updateTrackingAreas()
  }
  override func mouseMoved(with event:NSEvent) {
    let h=nearest(convert(event.locationInWindow,from:nil))
    if h != hovered{hovered=h;needsDisplay=true}
  }
  override func mouseExited(with event:NSEvent){hovered=nil;needsDisplay=true}

  override func mouseDown(with event:NSEvent) {
    let location=convert(event.locationInWindow,from:nil)
    if let editable=editableCount {
      if event.modifierFlags.contains(.option),let i=nearest(location),points.count>editable.lowerBound {
        points.remove(at:i);hovered=nil;onChange?(points);return
      }
      if event.clickCount==2,nearest(location)==nil,points.count<editable.upperBound,plot.contains(location) {
        var p=value(location)
        p.x=min(max(p.x,CGFloat(xRange.lowerBound)),CGFloat(xRange.upperBound))
        p.y=min(max(p.y,CGFloat(yRange.lowerBound)),CGFloat(yRange.upperBound))
        guard !points.contains(where:{$0.x==p.x}) else{return}
        points.append(p);points.sort{$0.x<$1.x}
        onChange?(points);return
      }
    }
    dragged=nearest(location)
  }
  override func mouseDragged(with event:NSEvent) {
    guard let i=dragged else{return}
    var p=value(convert(event.locationInWindow,from:nil))
    // Keep both axes ordered: between the neighbours.
    var lowX=xRange.lowerBound,highX=xRange.upperBound,lowY=yRange.lowerBound,highY=yRange.upperBound
    if i>0{lowX=max(lowX,Double(points[i-1].x)+xStep);lowY=max(lowY,Double(points[i-1].y))}
    if i<points.count-1{highX=min(highX,Double(points[i+1].x)-xStep);highY=min(highY,Double(points[i+1].y))}
    p.x=CGFloat(min(max(Double(p.x),lowX),max(lowX,highX)))
    p.y=CGFloat(min(max(Double(p.y),lowY),max(lowY,highY)))
    points[i]=p;hovered=i
  }
  override func mouseUp(with event:NSEvent) {
    if dragged != nil{dragged=nil;onChange?(points)}
  }

  /// What the monitor shows; the points are dragged on the Mac.
  var displayPicture:NSImage? {
    let scale=min(2,1024/max(1,bounds.width))
    guard bounds.width>=1,bounds.height>=1,let bitmap=NSBitmapImageRep(bitmapDataPlanes:nil,
      pixelsWide:Int(bounds.width*scale),pixelsHigh:Int(bounds.height*scale),bitsPerSample:8,samplesPerPixel:4,
      hasAlpha:true,isPlanar:false,colorSpaceName:.deviceRGB,bytesPerRow:0,bitsPerPixel:0) else{return nil}
    bitmap.size=bounds.size
    NSGraphicsContext.saveGraphicsState()
    defer{NSGraphicsContext.restoreGraphicsState()}
    NSGraphicsContext.current=NSGraphicsContext(bitmapImageRep:bitmap)
    draw(bounds)
    let image=NSImage(size:bounds.size)
    image.addRepresentation(bitmap)
    return image
  }

  override func draw(_ dirtyRect:NSRect) {
    NSColor(white:0,alpha:0.34).setFill();NSBezierPath(roundedRect:bounds,xRadius:12,yRadius:12).fill()
    ReadyControlStyle.border.setStroke();NSBezierPath(roundedRect:bounds.insetBy(dx:0.5,dy:0.5),xRadius:11.5,yRadius:11.5).stroke()
    let r=plot
    let small:[NSAttributedString.Key:Any]=[.font:NSFont.monospacedDigitSystemFont(ofSize:10,weight:.regular),
                                            .foregroundColor:ReadyControlStyle.note]
    for k in 0...4 {
      // Drawing the labels leaves their colour in the context.
      NSColor(white:1,alpha:0.12).setStroke()
      let fy=r.minY+r.height*CGFloat(k)/4,fx=r.minX+r.width*CGFloat(k)/4
      let h=NSBezierPath();h.move(to:NSPoint(x:r.minX,y:fy));h.line(to:NSPoint(x:r.maxX,y:fy));h.lineWidth=1;h.stroke()
      let v=NSBezierPath();v.move(to:NSPoint(x:fx,y:r.minY));v.line(to:NSPoint(x:fx,y:r.maxY));v.lineWidth=1;v.stroke()
      let yv=yRange.lowerBound+(yRange.upperBound-yRange.lowerBound)*Double(k)/4
      let xv=xRange.lowerBound+(xRange.upperBound-xRange.lowerBound)*Double(k)/4
      let ys=NSAttributedString(string:yLabel(yv),attributes:small)
      ys.draw(at:NSPoint(x:r.minX-6-ys.size().width,y:fy-ys.size().height/2))
      let xs=NSAttributedString(string:xLabel(xv),attributes:small)
      xs.draw(at:NSPoint(x:min(bounds.width-xs.size().width-2,max(r.minX-xs.size().width/2,fx-xs.size().width/2)),y:2))
    }
    guard !points.isEmpty else{return}
    let accent=NSColor(white:1,alpha:0.9)
    let line=NSBezierPath()
    line.move(to:NSPoint(x:r.minX,y:position(points[0]).y))
    for p in points{line.line(to:position(p))}
    line.line(to:NSPoint(x:r.maxX,y:position(points[points.count-1]).y))
    line.lineWidth=2;accent.setStroke();line.stroke()
    for(i,p)in points.enumerated() {
      let q=position(p),radius:CGFloat=i==hovered || i==dragged ? 6:4.5
      let dot=NSBezierPath(ovalIn:NSRect(x:q.x-radius,y:q.y-radius,width:radius*2,height:radius*2))
      NSColor.white.setFill();dot.fill()
    }
    if let marker {
      let q=position(CGPoint(x:min(max(Double(marker.x),xRange.lowerBound),xRange.upperBound),
                             y:min(max(Double(marker.y),yRange.lowerBound),yRange.upperBound)))
      let ring=NSBezierPath(ovalIn:NSRect(x:q.x-6,y:q.y-6,width:12,height:12))
      ReadyControlStyle.dark.setFill();ring.fill();NSColor.white.setStroke();ring.lineWidth=2;ring.stroke()
    }
    if let i=hovered ?? dragged,i<points.count {
      let p=points[i],q=position(p)
      let text=NSAttributedString(string:"\(xLabel(Double(p.x))) · \(yLabel(Double(p.y)))",attributes:[
        .font:NSFont.monospacedDigitSystemFont(ofSize:11,weight:.semibold),.foregroundColor:NSColor.white])
      let size=text.size()
      var box=NSRect(x:q.x+10,y:q.y+8,width:size.width+12,height:size.height+6)
      if box.maxX>bounds.width{box.origin.x=q.x-10-box.width}
      if box.maxY>bounds.height{box.origin.y=q.y-8-box.height}
      NSColor(white:0,alpha:0.75).setFill();NSBezierPath(roundedRect:box,xRadius:5,yRadius:5).fill()
      text.draw(at:NSPoint(x:box.minX+6,y:box.minY+3))
    }
  }
}
