import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function InstallDocumentation() {
    return <DocumentationPage page="install">
            <section>
            <h4 id="install">Download and install binaries</h4>

            <p>
                The only official download location is <a href="https://sptk.net/Downloads">here</a>.
                Select the latest SPTK version and your operating system, and download xmq_server package.
            </p>

            <p>
                Packages are named <code>XMQ-server</code> and install under <code>/usr/local</code>
                on Linux and FreeBSD. The server, the utilities, the configuration interface, and the load-test scenarios all
                come from that one package.
            </p>

            <p>
                The package file name carries the version and the architecture, so the commands
                below use a wildcard. Run them in the directory the package was downloaded to.
            </p>

            <h5>Debian and Ubuntu</h5>
            <pre className="userManualCode">{`sudo apt install ./xmq-server_*.deb`}</pre>

            <h5>Fedora and Oracle Linux</h5>
            <pre className="userManualCode">{`sudo dnf install ./XMQ-server-*.rpm`}</pre>

            <h5>FreeBSD</h5>
            <pre className="userManualCode">{`sudo pkg install ./XMQ-server-*.pkg`}</pre>

            <p>
                Installing through the package manager rather than <code>dpkg -i</code> or
                <code>rpm -i</code> lets it resolve the shared libraries the package depends on.
            </p>

            <h5>What gets installed</h5>
            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Path</th>
                    <th>Contents</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>/usr/local/bin</code></td>
                    <td><code>xmq_server</code> and the <code>xmq_pub</code>, <code>xmq_sub</code>,
                        <code>xmq_con</code>, <code>xmq_scn</code> utilities
                    </td>
                </tr>
                <tr>
                    <td><code>/etc/xmq/xmq_server.conf</code></td>
                    <td>Server configuration. An existing file is never overwritten by an upgrade</td>
                </tr>
                <tr>
                    <td><code>/etc/xmq/xmq_server.conf.template</code></td>
                    <td>The shipped defaults, refreshed on every upgrade, for comparison</td>
                </tr>
                <tr>
                    <td><code>/etc/xmq/certs</code></td>
                    <td>TLS certificates and keys installed from the SSL Keys page</td>
                </tr>
                <tr>
                    <td><code>/var/log/xmq</code></td>
                    <td>Server log</td>
                </tr>
                <tr>
                    <td><code>/usr/local/share/xmq</code></td>
                    <td>Load-test scenarios, host tuning files, helper scripts</td>
                </tr>
                </tbody>
            </table>

            <p>
                On Windows the equivalents live under <code>C:\ProgramData\xmq</code>, with the
                program files in <code>C:\Program Files\xmq</code>.
            </p>

            <h5>Running the server</h5>
            <p>
                The package installs a systemd unit, so on Linux the server is managed the usual way:
            </p>
            <pre className="userManualCode">{`sudo systemctl enable --now xmq_server
sudo systemctl status xmq_server
sudo journalctl -u xmq_server -f`}</pre>

            <p>
                The unit starts the broker with <code>Type=notify</code>, so <code>systemctl start</code>
                returns once the broker is serving rather than once the process exists: the broker
                reports <code>READY=1</code> itself, and one that could not open its MQTT listeners
                stays up with the configuration interface and says so in the status line. The same
                channel carries the <code>WatchdogSec=30</code> heartbeat, and it is sent only while
                the broker&apos;s one-second internal scan keeps advancing. A hung broker - a
                deadlock, a stuck storage write, a starved thread - stops answering, systemd aborts
                it, and <code>Restart=always</code> brings it back with the reason in the journal.
                On shutdown the broker reports <code>STOPPING=1</code> first, so a slow stop bounded
                by <code>TimeoutStopSec</code> is not taken for a hang. Started outside systemd - by
                hand, from an init script, in a container - the broker is unchanged: there is no
                notification socket, and nothing is sent.
            </p>

            <p>
                On FreeBSD the package installs an <code>rc.d</code> script instead:
            </p>
            <pre className="userManualCode">{`sudo sysrc xmq_server_enable=YES
sudo service xmq_server start
sudo service xmq_server status`}</pre>

            <p>
                On Windows, <code>xmq_server --install-service</code> registers it as a Windows
                service, and <code>--uninstall-service</code> removes it.
            </p>

            <p>
                Useful options when running it by hand:
            </p>
            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Option</th>
                    <th>Meaning</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>-c</code>, <code>--configuration-file</code></td>
                    <td>Use a configuration file other than the default</td>
                </tr>
                <tr>
                    <td><code>--check-config</code></td>
                    <td>Check the file selected by <code>-c</code> and exit, without starting anything
                        or changing the file. Names a value that is out of range and a listener
                        whose TLS material cannot be loaded &mdash; a start would not open that port
                        &mdash; and warns about keys nothing reads. Use it before a restart
                    </td>
                </tr>
                <tr>
                    <td><code>-l</code>, <code>--log-file</code></td>
                    <td>Write the log somewhere other than the configured path</td>
                </tr>
                <tr>
                    <td><code>--use-cpu-affinity</code></td>
                    <td>Pin threads to one hardware thread per physical core. Affinity is opt-in and
                        Linux-only; it understands CPU sets, so it cooperates with containers
                    </td>
                </tr>
                <tr>
                    <td><code>-d</code>, <code>--debug</code></td>
                    <td>Verbose logging, regardless of the configured levels</td>
                </tr>
                <tr>
                    <td><code>--set-password</code></td>
                    <td>Set an account's password and exit, reading the password from standard
                        input. The way to give the administrator a password where the
                        configuration interface cannot be reached &mdash; see below
                    </td>
                </tr>
                <tr>
                    <td><code>--version</code></td>
                    <td>Print the version and exit</td>
                </tr>
                </tbody>
            </table>

            <h5>Setting the administrator password without the interface</h5>

            <p>
                A freshly installed server has an administrator with no password, and until one is
                set the configuration interface answers on <code>127.0.0.1</code> only. On a machine
                with a console that is exactly right. Where there is no console it is a problem, so
                the password can also be set from the command line:
            </p>

            <pre className="userManualCode">{`sudo -u xmq xmq_server --set-password admin`}</pre>

            <p>
                It asks for the password without showing it, and from a pipe reads standard input
                instead, so the password never appears in the process list or the shell history.
                On a headless server the alternative is to forward the port &mdash;
                <code>ssh -L 18883:127.0.0.1:18883 the-server</code> &mdash; and use the interface
                as usual. In a Docker container, run it with{" "}
                <code>docker exec -it &lt;container&gt; xmq_server --set-password admin</code>, then
                restart the container; keep <code>/etc/xmq</code> on a volume and it stays set.
                On start the entrypoint also checks the configuration and prints a reason and stops
                if the mounted config is not usable, rather than bringing the broker up partway.
            </p>

            <p>
                Once the server runs, the configuration interface is reachable on port 18883 by
                default. On a server that has just been installed it answers on that machine only,
                at <code>https://127.0.0.1:18883</code>, and the <code>admin</code> account it
                created has no password: the interface signs the administrator in by itself and
                opens the <b>Initial Setup</b> page, and the password set there is what opens
                the interface to the rest of the network.
            </p>

            <div className="userManualNote">
                Nothing is shipped with a password. Until the administrator has one, the account
                cannot be used over MQTT at all and the interface cannot be reached from another
                machine &mdash; so the first sign-in has to be made from the server&apos;s own
                console, or through a forwarded port.
            </div>
            </section>
    </DocumentationPage>;
}
