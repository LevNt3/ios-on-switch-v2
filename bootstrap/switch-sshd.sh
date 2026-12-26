#!/var/jb/bin/sh
set -eu
umask 077
PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
export PATH

DIR=/var/jb/etc/ssh/switch
ETC=/var/jb/etc
PWD_MKDB=/var/jb/usr/sbin/pwd_mkdb
CONFIG="$DIR/sshd_config"
HOST_KEY="$DIR/ssh_host_ed25519_key"
AUTH_DST="$DIR/authorized_keys"
AUTH_SRC=/private/var/Switch/ssh/authorized_keys

# Under launchd inetd, stdin and stdout are the accepted TCP socket: keep helpers off both.
{
    if [ -L "$DIR" ]; then
        exit 1
    fi
    mkdir -p "$DIR"
    chown 0:0 "$DIR"
    chmod 0700 "$DIR"

    if [ ! -f "$ETC/spwd.db" ] && [ -f "$ETC/master.passwd" ] && [ -x "$PWD_MKDB" ]; then
        "$PWD_MKDB" -p "$ETC/master.passwd" || true
    fi

    if [ -L "$HOST_KEY" ]; then
        exit 1
    fi
    if [ ! -f "$HOST_KEY" ]; then
        tmp_key="$DIR/.ssh_host_ed25519_key.tmp.$$"
        rm -f "$tmp_key" "${tmp_key}.pub"
        if ! /var/jb/usr/bin/ssh-keygen -q -t ed25519 -N '' -f "$tmp_key"; then
            rm -f "$tmp_key" "${tmp_key}.pub"
            exit 1
        fi
        chown 0:0 "$tmp_key" "${tmp_key}.pub"
        chmod 0600 "$tmp_key"
        chmod 0644 "${tmp_key}.pub"
        # link(2) fails with EEXIST if a concurrent connection already installed the host key.
        if ln "$tmp_key" "$HOST_KEY"; then
            mv -f "${tmp_key}.pub" "${HOST_KEY}.pub" || rm -f "${tmp_key}.pub"
        else
            rm -f "${tmp_key}.pub"
        fi
        rm -f "$tmp_key"
    fi

    tmp_auth="$DIR/.authorized_keys.tmp.$$"
    rm -f "$tmp_auth"
    if [ ! -L "$AUTH_SRC" ] && [ -f "$AUTH_SRC" ]; then
        if grep -E '^(ssh-(ed25519|rsa|dss)|ecdsa-sha2-nistp(256|384|521)|sk-(ssh-ed25519|ecdsa-sha2-nistp256)@openssh\.com)[[:space:]]+[A-Za-z0-9+/]+={0,2}([[:space:]].*)?$' "$AUTH_SRC" >"$tmp_auth" && [ -s "$tmp_auth" ]; then
            chown 0:0 "$tmp_auth"
            chmod 0600 "$tmp_auth"
            mv -f "$tmp_auth" "$AUTH_DST"
        else
            rm -f "$tmp_auth" "$AUTH_DST"
        fi
    else
        rm -f "$AUTH_DST"
    fi
} </dev/null >/dev/null 2>&1

exec /var/jb/usr/sbin/sshd -i -f "$CONFIG"
