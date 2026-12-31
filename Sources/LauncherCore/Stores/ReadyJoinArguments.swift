// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Steam join data becomes literal game argv, never a shell command or a URI
/// executed by the launcher. Application/ownership selection is a separate gate.
public enum ReadyJoinArguments {
  public enum Failure:Error{case invalid,tooLarge,unterminatedQuote}
  public static func make(lobby:String?,connect:String?)throws->[String]{
    if let lobby{
      guard connect==nil,let id=UInt64(lobby),id>>56==1,(id>>52)&15==8,
        ((id>>32)&0xfffff)&0x40000 != 0,id&0xffffffff != 0 else{throw Failure.invalid}
      return ["+connect_lobby",String(id)]
    }
    guard let connect,!connect.isEmpty else{throw Failure.invalid}
    guard connect.utf8.count<=4096 else{throw Failure.tooLarge}
    guard !connect.unicodeScalars.contains(where:{CharacterSet.controlCharacters.contains($0)&&$0 != "\t"})else{throw Failure.invalid}
    var result=[String](),token="",quote:Character?,started=false
    let chars=Array(connect);var i=0
    func flush()throws{if started{result.append(token);token="";started=false;if result.count>64{throw Failure.tooLarge}}}
    while i<chars.count{
      let c=chars[i]
      if c=="\\"{
        if i+1<chars.count,chars[i+1]=="\""||chars[i+1]=="'"||chars[i+1]=="\\"{
          token.append(chars[i+1]);started=true;i+=2;continue
        }
        token.append(c);started=true;i+=1;continue
      }
      if let active=quote{if c==active{quote=nil}else{token.append(c)};started=true}
      else if c=="\""||c=="'"{quote=c;started=true}
      else if c==" "||c=="\t"{try flush()}
      else{token.append(c);started=true}
      i+=1
    }
    guard quote==nil else{throw Failure.unterminatedQuote};try flush()
    guard !result.isEmpty else{throw Failure.invalid};return result
  }
}
