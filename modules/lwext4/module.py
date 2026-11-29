import os
from osv.modules.filemap import FileMap

build_dir = 'build/' + os.environ['mode'] + '.' + os.environ['ARCH']

usr_files = FileMap()
if os.environ.get("fs_type") != 'ext':
    usr_files.add('${OSV_BASE}/' + build_dir + '/modules/lwext4/src/liblwext4.so').to('/usr/lib/liblwext4.so')
