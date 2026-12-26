// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../SwitchADI.h"

#include <cassert>
#include <cstdlib>
#include <unistd.h>

extern NSErrorDomain const SwitchSAPErrorDomain = @"com.brunostjohn.switch.fairplay";

static NSString *writeExecutableScript(NSString *dir, NSString *name, NSString *body)
{
    NSString *path = [dir stringByAppendingPathComponent:name];
    NSError *error = nil;
    assert([body writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:&error]);
    assert([[NSFileManager defaultManager] setAttributes:@{
        NSFilePosixPermissions : @0755
    }
                                            ofItemAtPath:path
                                                   error:&error]);
    return path;
}

int main(void)
{
    @autoreleasepool {
        NSString *root = [NSTemporaryDirectory()
            stringByAppendingPathComponent:[NSString stringWithFormat:@"switch-adi-test-%d", getpid()]];
        NSString *storage = [root stringByAppendingPathComponent:@"storage"];
        NSString *seedState = [root stringByAppendingPathComponent:@"seed.json"];
        NSString *envDump = [root stringByAppendingPathComponent:@"env.txt"];
        NSString *spawnCount = [root stringByAppendingPathComponent:@"spawns.txt"];

        NSError *error = nil;
        assert([[NSFileManager defaultManager] createDirectoryAtPath:root
                                         withIntermediateDirectories:YES
                                                          attributes:nil
                                                               error:&error]);
        assert([@"{\"Identifier\":\"AAAAAAAAAAAAAAAAAAAAAA==\",\"Provisioning\":\"AQID\"}"
            writeToFile:seedState
             atomically:YES
               encoding:NSUTF8StringEncoding
                  error:&error]);

        // Fake worker speaks the same newline-delimited JSON protocol as modern-adi serve.
        // On its first spawn it handles two requests and then exits (simulating idle exit)
        // so the test exercises F_SETNOSIGPIPE + transparent respawn without leaving zombies.
        NSString *script = [NSString
            stringWithFormat:
                @"#!/usr/bin/python3\n"
                 "import base64, json, os, sys\n"
                 "assert sys.argv[1] == 'serve'\n"
                 "open(%@, 'w').write(os.environ.get('SWITCH_MODERN_ADI_CACHE', ''))\n"
                 "spawns = 0\n"
                 "if os.path.exists(%@):\n"
                 "    spawns = int(open(%@).read().strip() or '0')\n"
                 "spawns += 1\n"
                 "open(%@, 'w').write(str(spawns))\n"
                 "handled = 0\n"
                 "for line in sys.stdin:\n"
                 "    req = json.loads(line)\n"
                 "    op = req['op']\n"
                 "    handled += 1\n"
                 "    if op == 'store':\n"
                 "        resp = {'ok': True, 'headers': {'X-Apple-Amd': base64.b64encode(b'otp123').decode(),\n"
                 "                                        'X-Apple-Amd-M': base64.b64encode(b'mid456').decode()}}\n"
                 "    elif op == 'grandslam':\n"
                 "        gs_path = req['state_path']\n"
                 "        prev = open(gs_path).read() if os.path.exists(gs_path) else 'missing'\n"
                 "        open(gs_path, 'w').write(prev + '+kept')\n"
                 "        resp = {'ok': True, 'headers': {'X-Apple-I-Md': 'gs-otp', 'X-Apple-I-Md-M': 'gs-mid',\n"
                 "                                        'X-Apple-I-Md-Rinfo': '42', 'X-State-Seen': prev}}\n"
                 "    elif op == 'sap_exchange':\n"
                 "        state = 1 if req.get('reset') else 0\n"
                 "        resp = {'ok': True, 'data': base64.b64encode(b'hello').decode(), 'state': state}\n"
                 "    elif op == 'sap_sign':\n"
                 "        resp = {'ok': True, 'signature': base64.b64encode(b'sig:' + "
                 "base64.b64decode(req['data'])).decode()}\n"
                 "    elif op == 'sap_teardown':\n"
                 "        resp = {'ok': True}\n"
                 "    elif op == 'store_provision_start':\n"
                 "        resp = {'ok': True, 'session': 55, 'data': base64.b64encode(b'cpim:' + "
                 "base64.b64decode(req['data'])).decode()}\n"
                 "    elif op == 'store_provision_finish':\n"
                 "        assert req['session'] == 55\n"
                 "        assert base64.b64decode(req['setting_info']) == b'setting'\n"
                 "        assert base64.b64decode(req['transport_key']) == b'transport'\n"
                 "        assert base64.b64decode(req['keybag']) == b'kb'\n"
                 "        open(sys.argv[2], "
                 "'w').write('{\"Identifier\":\"AAAAAAAAAAAAAAAAAAAAAA==\",\"Provisioning\":\"AQID\"}')\n"
                 "        resp = {'ok': True}\n"
                 "    elif op == 'store_erase':\n"
                 "        if os.path.exists(sys.argv[2]):\n"
                 "            os.remove(sys.argv[2])\n"
                 "        resp = {'ok': True}\n"
                 "    else:\n"
                 "        resp = {'ok': False, 'error': 'unknown op'}\n"
                 "    sys.stdout.write(json.dumps(resp) + '\\n')\n"
                 "    sys.stdout.flush()\n"
                 "    if spawns == 1 and handled >= 2:\n"
                 "        sys.exit(0)\n",
                [NSString stringWithFormat:@"'%@'", envDump], [NSString stringWithFormat:@"'%@'", spawnCount],
                [NSString stringWithFormat:@"'%@'", spawnCount], [NSString stringWithFormat:@"'%@'", spawnCount]];
        NSString *helper = writeExecutableScript(root, @"fake-modern-adi", script);

        setenv("SWITCH_MODERN_ADI_HELPER", helper.fileSystemRepresentation, 1);
        setenv("SWITCH_MODERN_ADI_STATE", seedState.fileSystemRepresentation, 1);
        setenv("SWITCH_MODERN_ADI_CACHE", "/custom/cache/dir", 1);

        SwitchADI *adi = [[SwitchADI alloc] initWithStorageDirectory:storage error:&error];
        assert(adi != nil && error == nil);

        NSDictionary<NSString *, NSData *> *amd1 = [adi anisetteWithType:2 error:&error];
        assert(amd1 != nil && error == nil);
        assert([amd1[@"otp"] isEqualToData:[NSData dataWithBytes:"otp123" length:6]]);
        assert([amd1[@"mid"] isEqualToData:[NSData dataWithBytes:"mid456" length:6]]);
        NSString *seenCache = [NSString stringWithContentsOfFile:envDump encoding:NSUTF8StringEncoding error:&error];
        assert([seenCache isEqualToString:@"/custom/cache/dir"]);

        int32_t state = -1;
        NSData *hello = [adi sapExchange:[NSData dataWithBytes:"cert" length:4] reset:YES state:&state error:&error];
        assert(hello != nil && error == nil && state == 1);
        assert([[NSString stringWithContentsOfFile:spawnCount encoding:NSUTF8StringEncoding
                                             error:nil] isEqualToString:@"1"]);

        NSDictionary<NSString *, NSData *> *amd2 = [adi anisetteWithType:2 error:&error];
        assert(amd2 != nil && error == nil);
        assert([[NSString stringWithContentsOfFile:spawnCount encoding:NSUTF8StringEncoding
                                             error:nil] isEqualToString:@"2"]);

        NSData *sig = [adi sapSign:[NSData dataWithBytes:"body" length:4] error:&error];
        assert(sig != nil && error == nil);
        assert([sig isEqualToData:[NSData dataWithBytes:"sig:body" length:8]]);

        NSString *gsPath = [storage stringByAppendingPathComponent:@"grandslam.json"];
        assert([@"existing-state" writeToFile:gsPath atomically:YES encoding:NSUTF8StringEncoding error:&error]);
        NSDictionary<NSString *, NSString *> *gs = [adi grandslamHeadersWithError:&error];
        assert(gs != nil && error == nil);
        assert([gs[@"X-Apple-I-MD"] isEqualToString:@"gs-otp"]);
        assert([gs[@"X-Apple-I-MD-M"] isEqualToString:@"gs-mid"]);
        assert([gs[@"X-Apple-I-MD-RINFO"] isEqualToString:@"42"]);
        assert([gs[@"X-State-Seen"] isEqualToString:@"existing-state"]);

        uint32_t sessionID = 0;
        NSData *cpim = [adi startStoreProvisioning:[NSData dataWithBytes:"spim" length:4]
                                         sessionID:&sessionID
                                             error:&error];
        assert(cpim != nil && error == nil && sessionID == 55);
        assert([cpim isEqualToData:[NSData dataWithBytes:"cpim:spim" length:9]]);
        assert([adi finishStoreProvisioningWithSessionID:sessionID
                                             settingInfo:[NSData dataWithBytes:"setting" length:7]
                                            transportKey:[NSData dataWithBytes:"transport" length:9]
                                                  keyBag:[NSData dataWithBytes:"kb" length:2]
                                                   error:&error]);
        assert(error == nil);
        assert([adi eraseStoreProvisioningWithError:&error]);
        assert(error == nil);

        [adi sapTeardown];
        [[NSFileManager defaultManager] removeItemAtPath:root error:nil];
    }
    return 0;
}
