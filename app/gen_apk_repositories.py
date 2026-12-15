import os

def trim(x, start, end):
    assert x.startswith(start)
    assert x.endswith(end)
    return x[len(start):-len(end)]

repos_file = []
if os.environ.get('ISH_KERNEL') == 'linux':
    release = os.environ['ALPINE_RELEASE']
    for repo in ('main', 'community'):
        repos_file.append(f'https://dl-cdn.alpinelinux.org/alpine/v{release}/{repo}')
else:
    APK_REPOSITORIES = [
        ('v3.19', 'main'),
        ('v3.19', 'community'),
    ]
    ARCH = 'x86' # TODO: support more archs
    for version, repo in APK_REPOSITORIES:
        with open(f'{os.environ["SRCROOT"]}/deps/aports/{version}/{repo}/{ARCH}/index.txt') as f:
            index_name = f.read()
        index_name = trim(index_name, 'APKINDEX-', '.tar.gz\n')
        repos_file.append(f'http://apk.ish.app/{index_name}/{repo}')

with open(os.path.join(os.environ['BUILT_PRODUCTS_DIR'], os.environ['CONTENTS_FOLDER_PATH'], 'repositories.txt'), 'w') as f:
    for line in repos_file:
        print(line, file=f)
