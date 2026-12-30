import { describe, expect, it } from 'vitest';

// test/unit/electron/updateChannels.test.ts

const {
    compareVersions,
    getReleaseUrl,
    getUpdateDiscoveryConfig,
    getUpdateProviderConfig,
    parseUpdateMetadataVersion,
    resolveReleaseChannel,
} = require('../../../electron/updateChannels.cjs') as {
    compareVersions: (left: string, right: string) => number;
    getReleaseUrl: (channel: string | null, version: string, releasesUrl: string) => string;
    getUpdateProviderConfig: (
        releaseChannel: {
            updaterChannel: string | null;
            updateEnabled: boolean;
        },
        github: { owner: string; repo: string },
    ) => Record<string, unknown> | null;
    getUpdateDiscoveryConfig: (
        releaseChannel: {
            updaterChannel: string | null;
            updateEnabled: boolean;
        },
        github: { owner: string; repo: string },
    ) => { format: string; url: string } | null;
    parseUpdateMetadataVersion: (text: string) => string;
    resolveReleaseChannel: (version: string, declaredChannel?: string | null) => {
        id: string;
        updaterChannel: string | null;
        allowPrerelease: boolean;
        updateEnabled: boolean;
    };
};

describe('release update channels', () => {
    it('uses packaged metadata before inferring a legacy version suffix', () => {
        expect(resolveReleaseChannel('0.7.0-beta.1', 'internal')).toMatchObject({
            id: 'internal',
            updaterChannel: null,
            updateEnabled: false,
        });
    });

    it.each([
        ['0.7.0', 'realeco'],
        ['0.7.0-beta.123', 'limo'],
        ['0.7.0-alpha.123', 'cielo'],
    ])('uses stable updates for %s including legacy %s builds', (version, channel) => {
        const stable = { id: 'realeco', updaterChannel: 'latest', allowPrerelease: false };
        expect(resolveReleaseChannel(version)).toMatchObject(stable);
        expect(resolveReleaseChannel(version, channel)).toMatchObject(stable);
        const releases = 'https://github.com/QCJLchina/LumaMusic/releases';
        expect(getReleaseUrl(channel, '2.0.1', releases)).toBe(releases + '/tag/v2.0.1');
    });

    it('uses the stable GitHub provider', () => {
        expect(getUpdateProviderConfig(
            resolveReleaseChannel('0.7.0', 'realeco'),
            { owner: 'QCJLchina', repo: 'LumaMusic' },
        )).toEqual({
            provider: 'github',
            owner: 'QCJLchina',
            repo: 'LumaMusic',
            channel: 'latest',
        });
    });

    it('uses the stable discovery endpoint even for legacy builds', () => {
        const github = { owner: 'QCJLchina', repo: 'LumaMusic' };

        expect(getUpdateDiscoveryConfig(resolveReleaseChannel('0.7.3', 'realeco'), github)).toEqual({
            format: 'yaml',
            url: 'https://github.com/QCJLchina/LumaMusic/releases/latest/download/latest.yml',
        });
        expect(getUpdateDiscoveryConfig(resolveReleaseChannel('0.7.4-beta.1', 'limo'), github)).toEqual({
            format: 'yaml',
            url: 'https://github.com/QCJLchina/LumaMusic/releases/latest/download/latest.yml',
        });
    });

    it('compares stable and timestamped prerelease versions', () => {
        expect(compareVersions('0.7.4', '0.7.3')).toBe(1);
        expect(compareVersions('0.7.4', '0.7.4-beta.1788851094')).toBe(1);
        expect(compareVersions('0.7.4-beta.1788851094', '0.7.4-beta.1788763093')).toBe(1);
        expect(compareVersions('0.7.4-alpha.2', '0.7.4-alpha.10')).toBe(-1);
        expect(compareVersions('v0.7.4', '0.7.4')).toBe(0);
    });

    it('reads the version from electron-builder channel metadata', () => {
        expect(parseUpdateMetadataVersion("version: 0.7.4-beta.1788851094\nfiles:\n  - url: LumaMusic.exe\n"))
            .toBe('0.7.4-beta.1788851094');
    });
});
