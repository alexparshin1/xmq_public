import React from "react";
import DocumentationIndex from "./DocumentationIndex";
import InstallDocumentation from "./InstallDocumentation";
import SetupDocumentation from "./SetupDocumentation";
import PersistenceDocumentation from "./PersistenceDocumentation";
import TestingDocumentation from "./TestingDocumentation";
import PermissionsDocumentation from "./PermissionsDocumentation";
import ExtensionsDocumentation from "./ExtensionsDocumentation";
import UserDatabaseDocumentation from "./UserDatabaseDocumentation";
import LdapDocumentation from "./LdapDocumentation";
import JwtDocumentation from "./JwtDocumentation";
import HttpAuthDocumentation from "./HttpAuthDocumentation";
import WebhookDocumentation from "./WebhookDocumentation";
import MosquittoImportDocumentation from "./MosquittoImportDocumentation";
import PrometheusDocumentation from "./PrometheusDocumentation";
import ClusterDocumentation from "./ClusterDocumentation";
import LoadBalancerDocumentation from "./LoadBalancerDocumentation";
import ProxyProtocolDocumentation from "./ProxyProtocolDocumentation";
import SizingDocumentation from "./SizingDocumentation";
import CommandLineUtilitiesDocumentation from "./CommandLineUtilitiesDocumentation";
import XmqConDocumentation from "./XmqConDocumentation";
import XmqPubDocumentation from "./XmqPubDocumentation";
import XmqRrDocumentation from "./XmqRrDocumentation";
import XmqSubDocumentation from "./XmqSubDocumentation";

const screens = {
    index: DocumentationIndex,
    install: InstallDocumentation,
    setup: SetupDocumentation,
    persistence: PersistenceDocumentation,
    testing: TestingDocumentation,
    permissions: PermissionsDocumentation,
    extensions: ExtensionsDocumentation,
    "user-database": UserDatabaseDocumentation,
    ldap: LdapDocumentation,
    jwt: JwtDocumentation,
    "http-auth": HttpAuthDocumentation,
    webhook: WebhookDocumentation,
    "mosquitto-import": MosquittoImportDocumentation,
    prometheus: PrometheusDocumentation,
    cluster: ClusterDocumentation,
    sizing: SizingDocumentation,
    "load-balancer": LoadBalancerDocumentation,
    "proxy-protocol": ProxyProtocolDocumentation,
    "command-line-utilities": CommandLineUtilitiesDocumentation,
    cli_con: XmqConDocumentation,
    cli_pub: XmqPubDocumentation,
    cli_rr: XmqRrDocumentation,
    cli_sub: XmqSubDocumentation
};

export default function Documentation({page = "index"}) {
    const Screen = screens[page];
    return <Screen/>;
}
