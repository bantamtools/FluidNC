// Copyright (c) 2026 Bantam Tools
// Use of this source code is governed by a GPLv3 license (see LICENSE).
#pragma once

// The HTTP gate (device only): every HTTP route calls it first. While the
// machine is enforcing, a request passes only with a valid BTS1 signature,
// or unsigned when it is on the discovery list (HttpRules.h). While the
// machine is open every call returns Allow before reading anything, so open
// mode behaves exactly as stage 1.
//
// The decisions are pure and host-tested (HttpRules.h, tests/HttpRulesTest.cpp);
// this file reads the request from the web server core and sends the reply.
// Runs on the wifi task only (one handleClient() at a time); the per-request
// state below is touched by that task only.
#include "../Config.h"  // ENABLE_WIFI

#ifdef ENABLE_WIFI

#    include <string>

class WebServer;
class String;

namespace Pairing {

    enum class Gate { Allow, Refused };

    // The URL query argument `name` where the core keeps it, borrowed, never
    // copied (WebServer::arg returns a String copy, which can fail to
    // allocate under heap pressure and read as empty): the first of the
    // core's indexed arguments with that name, or null when none has it. The
    // key must be `name` exactly, length included (HttpRules::queryKeyIs): a
    // key decoded from "token%00x" is not `token`.
    // `count` is set to how many of them carry the name, so a caller can
    // refuse a repeated key. For GET and HEAD the indexed arguments are the
    // URL query only (a form field cannot shadow it, as arg(name) would let
    // one). A key with no '=' never reaches them: the core drops it while
    // parsing (Parsing.cpp _parseArguments). Valid until the next request.
    // Any mode.
    const String* queryArgRef(WebServer& s, const char* name, int& count);

    // In a route handler, first. On refusal it has sent the 401 or 400
    // itself and the handler must return without doing anything else.
    // bodyHashHexOrNull: null lets the gate choose the body hash from the
    // request (the empty-string hash for no body, the SHA-256 of a plain
    // body); non-null replaces it, the caller vouching for the value. A
    // multipart request is decided at UPLOAD_FILE_START (gateUploadStart) and
    // this call replays that decision; a multipart request with no START, or
    // with any form field besides the file, is refused 400.
    // outClientId: the signing client, or empty for an unsigned request
    // (discovery while enforcing, or any request while open).
    Gate gate(WebServer& s, const char* bodyHashHexOrNull, std::string* outClientId);

    // The request's plain body where the core keeps it (its last argument,
    // named "plain"), or null when the headers do not classify the body as
    // plain or that argument is not the whole body. The gate hashes exactly
    // these bytes, so a handler that reads its body here dispatches what was
    // verified (a URL argument named "plain" is never taken for it). Valid
    // until the next request. Any mode.
    const String* plainBody(WebServer& s);

    // The request's plain body was cut short by the core (a NUL in it):
    // HttpRules::plainBodyCut applied to the core's arguments. Any mode.
    bool plainBodyCut(WebServer& s);

    // What a handler reads as its "plain" body (HttpRules::plainSource), or
    // null when there is none:
    //   while enforcing with a body, the plainBody view itself: the bytes the
    //   gate hashed, borrowed, never copied (fix round 2);
    //   otherwise (open mode, as main read it, a URL "plain" winning over the
    //   body; or enforcing with no body, a signed URL "plain") the core's
    //   arg("plain") copied into `owned`. A copy that could not allocate (an
    //   invalid String) returns null with `failed` set; the caller answers
    //   with its existing error. Open mode never classifies the body.
    const String* handlerPlain(WebServer& s, String& owned, bool& failed);

    // In an upload callback at UPLOAD_FILE_START, before any reservation,
    // open or other side effect. Decides once per request from the URL query
    // arguments only (the core has not merged the form fields yet), with the
    // sha256 query argument as the body hash. A request the headers do not
    // classify as multipart is refused 400 here. Sends nothing: the route
    // handler's gate() sends the stored refusal after the body is read.
    Gate gateUploadStart(WebServer& s);

    // This request's UPLOAD_FILE_START was refused: the upload callbacks
    // ignore its WRITE, END and ABORTED events.
    bool uploadRefused();

    // This request's UPLOAD_FILE_START was decided by the gate (the machine
    // was enforcing then) and allowed. The v1 upload contract applies exactly
    // when this is true, whatever the mode is by the time a later event runs.
    bool uploadSigned();

    // Which file part of this request the current UPLOAD_FILE_START is: 0 for
    // the first. Counted in open mode too; read after gateUploadStart.
    int uploadPartIndex();

    // The client that signed this request's accepted UPLOAD_FILE_START, or
    // empty (open mode, unsigned, refused, or no START yet). The upload code's
    // WebSocket error report routes by PAGEID only to that client's socket.
    std::string uploadClientId();

    // Forget the per-request state. Web_Server::handle calls it before every
    // handleClient(), which parses and handles at most one request.
    void resetRequest();

}  // namespace Pairing

#endif
