import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function VerifySetupDocumentation() {
    return <DocumentationPage page="verify-setup">
        <section>
            <h4 id="testing-setup">Verify setup</h4>

            <p>
                Three small utilities are enough to prove an installation works. All of them take
                <code>-h</code> host, <code>-p</code> port, <code>-u</code> username,
                <code>--password</code>, and <code>--version</code>.
            </p>

            <h5>Is the server up?</h5>
            <pre className="userManualCode">{`systemctl status xmq_server
tail -f /var/log/xmq/xmq_server.log`}</pre>

            <p>
                The log names each listener it opened at startup, and says which storage it is
                using: a Redis address, or <code>memory</code> when persistence is off or Redis
                could not be reached.
            </p>

            <h5>Subscribe and publish</h5>

            <p>
                In one terminal, subscribe. In another, publish, and watch it arrive:
            </p>

            <pre className="userManualCode">{`xmq_sub -h localhost -p 1883 -u user --password secret -t "test/#" -q 1 -v

xmq_pub -h localhost -p 1883 -u user --password secret -t test/hello -m "it works"`}</pre>

            <p>
                Useful <code>xmq_pub</code> options: <code>-r</code> repeats the message a number of
                times, <code>-g</code> paces it to a rate, <code>-f</code> takes the payload from a
                file, <code>-s</code> reads it from standard input, and <code>-l</code> stamps a
                send timestamp into the payload so latency can be measured at the far end.
            </p>

            <h5>Testing TLS</h5>
            <pre className="userManualCode">{`xmq_sub -h localhost -p 8883 -u user --password secret \\
        -t "test/#" -q 1 -v --cafile /etc/xmq/certs/ca.crt`}</pre>

            <p>
                If this fails while the plain port works, the certificates are the place to look:
                the server log says whether it managed to load them at startup.
            </p>

            <h5>Many connections at once</h5>

            <p>
                <code>xmq_con</code> opens a number of sessions and holds them, which is the quickest
                way to see whether the host limits are in place:
            </p>

            <pre
                className="userManualCode">{`xmq_con -h localhost -p 1883 -u user --password secret -n 10000 --show-counters`}</pre>

            <p>
                If it stops short of the number asked for, the file descriptor limit is the usual
                cause, on whichever host ran out first. Check both, then see the tuning section.
            </p>

            <h5>Checking a bridge</h5>

            <p>
                Subscribe on the remote broker, publish on XMQ, and confirm the message crosses:
            </p>

            <pre className="userManualCode">{`xmq_sub -h remote-broker -p 1883 -t "bridged/#" -q 1 -v

xmq_pub -h localhost -p 1883 -u user --password secret -t bridged/test -m "over the bridge"`}</pre>

            <p>
                Nothing arriving usually means the bridge is disabled, its topic pattern does not
                cover the topic, or its direction excludes it. The server log, with
                <b>Connections</b> at <code>DEBUG</code>, shows the bridge connecting and how many
                topics it subscribed to.
            </p>
        </section>
    </DocumentationPage>;
}
