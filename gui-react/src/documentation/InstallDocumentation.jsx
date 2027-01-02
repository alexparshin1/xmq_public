import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function InstallDocumentation() {
    return <DocumentationPage page="install">
            <section>
            <h4 id="install">Install XMQ</h4>

            <p>
                XMQ can be installed from the Ubuntu PPA, from the Snap Store, from a binary
                package for your operating system, or built from source.
            </p>

            <h5 id="install-snap">Linux: Install from Snap Store</h5>

            <p>
                On Linux systems with snapd, the broker is published in the Snap Store as{" "}
                <code>xmq-broker</code>. The snap is a strict-confinement service, currently
                built for amd64, and starts the broker as soon as it is installed.
            </p>

            <pre className="userManualCode">{`sudo snap install xmq-broker`}</pre>

            <p>
                Configuration, certificates, accounts, logs and default backup and trace files
                live under <code>/var/snap/xmq-broker/common</code> rather than under{" "}
                <code>/etc/xmq</code> and <code>/var/log/xmq</code>. Set the administrator
                password once and restart the broker:
            </p>

            <pre className="userManualCode">{`printf '%s' 'choose-a-password' | sudo snap run xmq-broker.xmq-server --set-password admin
sudo snap restart xmq-broker`}</pre>

            <p>
                The configuration interface is on <code>https://127.0.0.1:18883</code> until
                the password is set. Service logs are available with{" "}
                <code>snap logs xmq-broker</code>, and{" "}
                <code>sudo snap run xmq-broker.xmq-server --check-config</code> checks the live
                configuration.
            </p>

            <h5 id="install-ppa">Ubuntu, Debian, Linux Mint: Install from PPA</h5>

            <p>
                The official PPA is <code>ppa:alexeyparshin/xmq</code>. It currently builds
                for Ubuntu 24.04 (noble) and derivatives based on it, including Linux Mint 22.
                On another Debian or Ubuntu release, use the downloaded package or build from
                source instead.
            </p>

            <pre className="userManualCode">{`sudo add-apt-repository ppa:alexeyparshin/xmq
sudo apt update
sudo apt install xmq-server`}</pre>

            <p>
                The PPA package installs under <code>/usr</code>: binaries in
                <code>/usr/bin</code>, the web interface in <code>/usr/lib/xmq</code> and
                extensions in <code>/usr/lib/xmq-extensions</code>.
            </p>

            <h5 id="install-package">Linux, Windows, FreeBSD: Download and install package</h5>

            <p>
                The only official download location is <a href="https://xmq.sptk.net/downloads">here</a>.
                Select the latest XMQ version and your operating system, and download the
                XMQ server package.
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

            <pre className="userManualCode">{`# Debian and Ubuntu
sudo apt install ./xmq-server_*.deb

# Fedora and Oracle Linux
sudo dnf install ./xmq-server-*.rpm

# FreeBSD
sudo pkg install ./XMQ-server-*.pkg`}</pre>

            <p>
                Installing through the package manager rather than <code>dpkg -i</code> or
                <code>rpm -i</code> lets it resolve the shared libraries the package depends on.
                On Windows, run the downloaded <code>XMQ-*.exe</code> installer.
            </p>

            <h5 id="install-source">Install from source</h5>

            <p>
                The broker uses C++20 and CMake 3.15 or newer. Install a C++20 compiler, CMake,
                Node.js with npm, OpenSSL, PCRE2, zlib, and GoogleTest development headers and
                libraries. On Windows, use a C++20-capable Visual Studio toolchain and the
                Windows SDK. Brotli is optional. The build needs network access the first time
                <code>npm ci</code> installs the web interface dependencies.
            </p>

            <p>
                Clone the XMQ source first: the file <code>VERSION.SPTK.txt</code> in the XMQ source
                directory names the exact SPTK version required for this build (for XMQ 1.2.4 that
                is 5.6.26). Install <a href="https://github.com/alexparshin1/sptk5">SPTK</a> at that
                version and make sure <code>wsdl2cxx</code> from that installation is on
                <code>PATH</code>:
            </p>

            <pre className="userManualCode">{`git clone https://github.com/alexparshin1/xmq_public.git
cd xmq_public
SPTK_VERSION=$(cat VERSION.SPTK.txt)
cd ..
git clone --branch "$SPTK_VERSION" https://github.com/alexparshin1/sptk5.git
cmake -S sptk5/code -B sptk5-build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build sptk5-build --parallel
cmake --install sptk5-build
export PATH="$HOME/.local/bin:$PATH"`}</pre>

            <p>
                Then build and install XMQ. On Windows, add <code>--config Release</code> to the
                build commands and use a C++20-capable Visual Studio generator; the test binary
                is built only when explicitly requested.
            </p>

            <pre className="userManualCode">{`cmake -S xmq_public -B xmq-build -DCMAKE_BUILD_TYPE=Release -DBUILD_WITH_COVERAGE=OFF -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build xmq-build --parallel
cmake --install xmq-build`}</pre>

            <p>
                The build generates files under <code>service/</code> from <code>xmq.wsdl</code>,
                so the source checkout must be writable while configuring and building.
            </p>

            <h5>What gets installed</h5>
            <p>
                The PPA package installs to <code>/usr</code>. The downloaded Linux and FreeBSD
                package installs under <code>/usr/local</code>; the paths in the table are for that
                package unless noted otherwise.
            </p>
            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Path</th>
                    <th>Contents</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>/usr/local/bin</code> (PPA: <code>/usr/bin</code>)</td>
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
                    <td><code>/usr/local/lib/xmq</code> (PPA: <code>/usr/lib/xmq</code>)</td>
                    <td>Web interface files served by the broker</td>
                </tr>
                <tr>
                    <td><code>/var/log/xmq</code></td>
                    <td>Server log</td>
                </tr>
                <tr>
                    <td><code>/usr/local/share/xmq</code> (PPA: <code>/usr/share/xmq</code>)</td>
                    <td>Load-test scenarios, host tuning files, helper scripts</td>
                </tr>
                </tbody>
            </table>

            <p>
                On Windows the equivalents live under <code>C:\ProgramData\xmq</code>, with the
                program files in <code>C:\Program Files\xmq</code>. In the snap, configuration,
                certificates, accounts and logs live under{" "}
                <code>/var/snap/xmq-broker/common</code>, the web interface is under{" "}
                <code>/snap/xmq-broker/current/lib/xmq</code>, and the binaries are under{" "}
                <code>/snap/xmq-broker/current/bin</code>.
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
                When installed from the snap, the broker is managed by snapd instead of the
                package&apos;s systemd unit:
            </p>
            <pre className="userManualCode">{`sudo snap services xmq-broker
sudo snap restart xmq-broker
snap logs xmq-broker`}</pre>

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
